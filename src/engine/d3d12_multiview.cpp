// The D3D12 multi-view service (d3d12_multiview.h).
//
// Safety rules this file keeps (each a crash or device-removal risk otherwise):
//  - a twin is bound only at a draw, only when a session started, the service hasn't failed safe and the list's root
//    signature has our CBV bound (the constants exist from the first root signature we append to, zero: flag 0);
//  - every record of a game object (a pipeline's twin, a room texture) goes when the object does: a private-data
//    sentinel on it is released with it; a compute pipeline made at an address drops what that address held;
//  - a both-slice view is made only after the resource's real desc says two layers, and bound only while the resource
//    is still a room texture; a descriptor copied over a game view's handle drops our record of it;
//  - slice 1 follows slice 0's states: each game barrier on one subresource of a room texture is mirrored to slice
//    1's; enhanced barriers or render passes on a room texture make the service fail safe (it can't follow those).
#include "engine/d3d12_multiview.h"

#include <windows.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <intrin.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "engine/code_patch.h"
#include "engine/d3d12_focus_cull_logic.h"
#include "engine/d3d12_gpu_profile.h"
#include "engine/dxil_rewrite.h"
#include "engine/fsr_upscale.h"
#include "engine/object_vtable.h"
#include "engine/shader_dump.h"
#include "engine/texture_widen.h"
#include "log.h"
#include "quad/focus_turn.h"

using Microsoft::WRL::ComPtr;

extern "C" {
size_t simqvfr_slot_CreateCommittedResource(void);
size_t simqvfr_slot_CreateCommittedResource1(void);
size_t simqvfr_slot_CreateCommittedResource2(void);
size_t simqvfr_slot_CreateCommittedResource3(void);
size_t simqvfr_slot_CreatePlacedResource(void);
size_t simqvfr_slot_CreateRootSignature(void);
size_t simqvfr_slot_CreateGraphicsPipelineState(void);
size_t simqvfr_slot_CreateComputePipelineState(void);
size_t simqvfr_slot_CreatePipelineState(void);
size_t simqvfr_slot_LoadGraphicsPipeline(void);
size_t simqvfr_slot_LoadComputePipeline(void);
size_t simqvfr_slot_LoadPipeline(void);
size_t simqvfr_slot_CreateRenderTargetView(void);
size_t simqvfr_slot_CreateDepthStencilView(void);
size_t simqvfr_slot_CreateShaderResourceView(void);
size_t simqvfr_slot_CreateUnorderedAccessView(void);
size_t simqvfr_slot_CopyDescriptors(void);
size_t simqvfr_slot_CopyDescriptorsSimple(void);
size_t simqvfr_slot_CreateCommandList(void);
size_t simqvfr_slot_CreateCommandList1(void);
size_t simqvfr_slot_Reset(void);
size_t simqvfr_slot_Close(void);
size_t simqvfr_slot_SetPipelineState(void);
size_t simqvfr_slot_SetGraphicsRootSignature(void);
size_t simqvfr_slot_RSSetViewports(void);
size_t simqvfr_slot_RSSetScissorRects(void);
size_t simqvfr_slot_OMSetRenderTargets(void);
size_t simqvfr_slot_ClearRenderTargetView(void);
size_t simqvfr_slot_ClearDepthStencilView(void);
size_t simqvfr_slot_DrawInstanced(void);
size_t simqvfr_slot_DrawIndexedInstanced(void);
size_t simqvfr_slot_ExecuteIndirect(void);
size_t simqvfr_slot_CopyResource(void);
size_t simqvfr_slot_CopyBufferRegion(void);
size_t simqvfr_slot_Dispatch(void);
size_t simqvfr_slot_SetComputeRootSignature(void);
size_t simqvfr_slot_SetGraphicsRootDescriptorTable(void);
size_t simqvfr_slot_SetComputeRootDescriptorTable(void);
size_t simqvfr_slot_CopyTextureRegion(void);
size_t simqvfr_slot_CreateDescriptorHeap(void);
size_t simqvfr_slot_ResourceBarrier(void);
size_t simqvfr_slot_EnhancedBarrier(void);
size_t simqvfr_slot_BeginRenderPass(void);
size_t simqvfr_slot_ResourceGetDesc(void);
size_t simqvfr_slot_ResourceGetDesc1(void);
size_t simqvfr_slot_ResourceSlots(void);
size_t simqvfr_slot_SetComputeRoot32BitConstant(void);
size_t simqvfr_slot_SetComputeRoot32BitConstants(void);
size_t simqvfr_slot_SetComputeRootConstantBufferView(void);
size_t simqvfr_slot_SetComputeRootShaderResourceView(void);
size_t simqvfr_slot_SetComputeRootUnorderedAccessView(void);
size_t simqvfr_slot_SetGraphicsRootUnorderedAccessView(void);
size_t simqvfr_slot_SetGraphicsRootConstantBufferView(void);
size_t simqvfr_slot_SetDescriptorHeaps(void);
size_t simqvfr_slot_EndRenderPass(void);
size_t simqvfr_slot_CreateConstantBufferView(void);
size_t simqvfr_slot_ResolveSubresource(void);
size_t simqvfr_slot_ExecuteCommandLists(void);
size_t simqvfr_slot_CreateCommandSignature(void);
size_t simqvfr_slot_HeapGetDesc(void);
size_t simqvfr_slot_HeapSlots(void);
size_t simqvfr_slot_SetGraphicsRoot32BitConstant(void);
size_t simqvfr_slot_SetGraphicsRoot32BitConstants(void);
size_t simqvfr_slot_SetGraphicsRootShaderResourceView(void);
size_t simqvfr_slot_IASetPrimitiveTopology(void);
size_t simqvfr_slot_IASetVertexBuffers(void);
size_t simqvfr_slot_IASetIndexBuffer(void);
size_t simqvfr_slot_OMSetBlendFactor(void);
size_t simqvfr_slot_OMSetStencilRef(void);
size_t simqvfr_slot_SetPredication(void);
size_t simqvfr_slot_SetViewInstanceMask(void);
size_t simqvfr_slot_WriteBufferImmediate(void);
size_t simqvfr_slot_RSSetShadingRate(void);
size_t simqvfr_slot_RSSetShadingRateImage(void);
size_t simqvfr_slot_ClearUnorderedAccessViewUint(void);
size_t simqvfr_slot_ClearUnorderedAccessViewFloat(void);
}

namespace simqvfr::mv12 {
namespace {

using List = ID3D12GraphicsCommandList;

// ---- state ----

Options opts;
std::atomic<bool> hooked{false};
std::atomic<bool> sessionOk{false};
std::atomic<bool> failed{false};
std::atomic<uint64_t> counts[kCounts] = {};
void bump(Count c, uint64_t n = 1) {
    counts[c].fetch_add(n, std::memory_order_relaxed);
}
// The memory guard's shedding (vram_frame): while the process is over the OS's budget nothing new of ours is made and
// our optional buffers are let go; the focus views stay on (pausing them frees nothing). Restored once under the lower
// mark for a while (never a fail-safe for the session).
std::atomic<bool> vramOver{false};
bool is_active() {
    return sessionOk.load(std::memory_order_acquire) && !failed.load(std::memory_order_acquire);
}
// Instance doubling's own counts (not mv12::Count: the ABI mirrors that list). Stereo draws under a ready twin left as
// the game made them, by DoubleVerdict; stereo ExecuteIndirects left so, by EiLeft; argument bytes copied.
std::atomic<uint64_t> leftAlone[4] = {};
enum EiLeft { kEiNoSignature, kEiNotDraw, kEiTooBig, kEiRingFull, kEiNoRing, kEiState, kEiLefts };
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
// ... split draws whose focus views read the eye masks (no mask slot of ours to read); the tests' control: such a draw
// a blocker, its focus views left out (the way before)
std::atomic<uint64_t> splitEyeMasks{0};
std::atomic<bool> splitMasksBlock{false};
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
std::atomic<uint64_t> blockedBy[kBlockCauses] = {};
constexpr int kMixedSaidEach = 8;
std::atomic<int> mixedSaid[static_cast<int>(kBlockCauses) + static_cast<int>(kEiLefts)] = {};
std::atomic<int64_t> stereoPending{0};
std::atomic<uint64_t> twinWaits{0}, twinWaitTicks{0};
std::atomic<bool> refusedDrawn{false};
std::mutex refusedLock;
std::string refusedWhy;  // under refusedLock

thread_local int ownCalls = 0;  // our own creations and calls on this thread: passed through as asked
struct Own {
    Own() { ++ownCalls; }
    ~Own() { --ownCalls; }
};
thread_local bool wantRealDesc = false;  // our own GetDesc calls on a room texture: its real two layers

std::atomic<int> said[128] = {};  // (by Said, below)
bool say(int kind, int most = 16) {
    return said[kind].fetch_add(1, std::memory_order_relaxed) < most;
}
enum Said {
    kSayRoom,
    kSayRoomFail,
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
    kSayCount
};
static_assert(kSayCount <= 128, "said[] holds every Said");

struct Room {
    DXGI_FORMAT format;
    uint32_t mips, samples;
    uint64_t generation;
    uint64_t bytes = 0;  // both slices, as the device sizes them
    uint64_t slice = 0;  // ... of them the second slice's (ours: the game asked for one)
};
std::atomic<uint64_t> roomBytes{0}, roomSliceBytes{0};  // the rooms alive, both slices; of them the second slices
std::atomic<uint32_t> roomsLive{0};
SRWLOCK roomLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, Room> rooms;  // under roomLock; no reference held (the sentinel drops it)
std::atomic<uint64_t> roomGeneration{0};
std::atomic<ID3D12Resource*> lastDepthRoom{nullptr};  // the room last bound as a depth target (no reference)

bool room_of(ID3D12Resource* r, Room* out = nullptr) {
    if (!r) return false;
    AcquireSRWLockShared(&roomLock);
    const auto it = rooms.find(r);
    const bool found = it != rooms.end();
    if (found && out) *out = it->second;
    ReleaseSRWLockShared(&roomLock);
    return found;
}

// Slice 1's freshness per room texture (SliceWrites: by the writes D3D12 shows, never a game's pass order), and the
// room texture each texture outside the room was last copied from (an unseen writer's input traced to its room).
SRWLOCK freshLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, SliceWrites> freshness;       // under freshLock
std::unordered_map<ID3D12Resource*, ID3D12Resource*> copiedFrom;  // under freshLock
std::atomic<uint64_t> writeSeq{0};
std::atomic<uint64_t> unknownWrites{0};  // dispatches whose writes weren't enumerated (an unseen writer's window)
// The frame's pass graph (PassGraph): which stale reads feed the image the final pass makes.
SRWLOCK graphLock = SRWLOCK_INIT;
PassGraph graph;  // under graphLock
void graph_wrote(const void* out, const void* in) {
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
// A write into a room texture by `list` (the one recording it): both slices, or slice 0 only (its writer and why, and
// the room it came from if any).
void note_write(ListState* list, ID3D12Resource* r, bool both, const void* writer = nullptr, const char* why = nullptr,
                ID3D12Resource* from = nullptr) {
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
void note_copied_from(ID3D12Resource* made, ID3D12Resource* room) {
    if (!(opts.stages & kStagePost)) return;
    graph_wrote(made, room);
    AcquireSRWLockExclusive(&freshLock);
    copiedFrom[made] = room;
    ReleaseSRWLockExclusive(&freshLock);
}
void forget_freshness(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&freshLock);
    freshness.erase(r);
    copiedFrom.erase(r);
    for (auto it = copiedFrom.begin(); it != copiedFrom.end();)
        it = it->second == r ? copiedFrom.erase(it) : std::next(it);
    ReleaseSRWLockExclusive(&freshLock);
}

SRWLOCK rootLock = SRWLOCK_INIT;
std::unordered_map<ID3D12RootSignature*, uint32_t> roots;  // our parameter's index
std::unordered_map<ID3D12RootSignature*, uint32_t> rootMasks;  // focus screen masks: our table's index (under rootLock)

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
};
SRWLOCK twinLock = SRWLOCK_INIT;
std::unordered_map<ID3D12PipelineState*, std::shared_ptr<Twin>> twins;  // the game's pipeline -> its twin
std::atomic<uint64_t> twinGeneration{0};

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
SRWLOCK vsHashLock = SRWLOCK_INIT;
std::unordered_map<ID3D12PipelineState*, std::pair<uint64_t, uint64_t>> vsHashes;  // census: VS / PS containers' hashes
SRWLOCK pipeLock = SRWLOCK_INIT;
std::unordered_map<ID3D12PipelineState*, PipeKind> pipeKinds;
void set_kind(ID3D12PipelineState* p, PipeKind k) {
    AcquireSRWLockExclusive(&pipeLock);
    pipeKinds[p] = k;
    ReleaseSRWLockExclusive(&pipeLock);
}
PipeKind kind_of(ID3D12PipelineState* p) {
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
};
SRWLOCK viewLock = SRWLOCK_INIT;
std::unordered_map<SIZE_T, View> views;  // the game's RTV / DSV handle -> ours
ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
UINT rtvStep = 0, dsvStep = 0;
uint32_t rtvUsed = 0, dsvUsed = 0;
constexpr uint32_t kRtvSlots = 4096, kDsvSlots = 1024;
std::unordered_map<SIZE_T, uint32_t> rtvSlotOf, dsvSlotOf;

// ---- the constants: an upload ring, four views a frame (flag 0, flag 1, then each eye's own for its per-eye
// twins: F1b stage 2), zero (flag 0) until the first frame ----
// (4, 5: each eye's per-eye rows with no mask slot resolved; then, for a mask producer's twin, each eye's rows with
// row 7.w each pattern of kMaskUnmappedPlaces bits: its mapped bindings read at the eye's resolution; last, flag 1 with
// no mask slot resolved: a split draw's focus views where the mask table isn't ours to read, the eye masks)
constexpr uint32_t kMaskUnmappedPlaces = 4;
constexpr uint32_t kRowFocusNoMasks = 6 + 2 * (1u << kMaskUnmappedPlaces);
constexpr uint32_t kViewsPerFrame = kRowFocusNoMasks + 1;

constexpr uint32_t kFrames = 8;
SRWLOCK constantsLock = SRWLOCK_INIT;
ComPtr<ID3D12Resource> constants;
uint8_t* constantsMapped = nullptr;
std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> constantsVa{0};
std::atomic<uint32_t> frameSlot{0};
std::atomic<bool> geometryKnown{false};
SRWLOCK geometryLock = SRWLOCK_INIT;
Geometry geometry;  // under geometryLock
Geometry slotGeometry[kFrames];  // under geometryLock: what each ring slot's constants were written from (kFrames)
SRWLOCK tangentLock = SRWLOCK_INIT;
float eyeTan[2][4] = {};  // under tangentLock (eye_tangents)
bool eyeTanKnown = false;
std::atomic<uint64_t> frames{0};
std::atomic<ULONGLONG> sessionTick{0}, firstFrameTick{0}, hooksTick{0};

// ---- our hooks' own time on the game's threads, until the first frame (the launch: the game makes its pipelines) ----

struct HookStats {
    std::atomic<uint64_t> calls{0}, ours{0}, d3d12{0}, slowest{0}, threads{0};  // (QPC ticks)
};
HookStats hookStats[kHookKinds];
std::atomic<bool> timingAlways{false};
thread_local uint32_t timedKinds = 0;  // the kinds this thread was counted in (threads per kind)
int64_t ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
double ms(uint64_t t) {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    return static_cast<double>(t) / perMs;
}
// One hook call: its whole time, less what d3d12() wrapped (the call into D3D12 it passes on), is ours. Our own calls
// (Own) aren't counted again; after the first frame nothing is timed.
class HookClock {
  public:
    explicit HookClock(HookKind kind)
        : kind_(kind),
          on_(!ownCalls &&
              (frames.load(std::memory_order_relaxed) == 0 || timingAlways.load(std::memory_order_relaxed))),
          start_(on_ ? ticks() : 0) {}
    ~HookClock() {
        if (!on_) return;
        const int64_t total = ticks() - start_;
        const uint64_t ours = static_cast<uint64_t>(std::max<int64_t>(0, total - inD3d12_));
        HookStats& s = hookStats[kind_];
        s.calls.fetch_add(1, std::memory_order_relaxed);
        s.ours.fetch_add(ours, std::memory_order_relaxed);
        s.d3d12.fetch_add(static_cast<uint64_t>(inD3d12_), std::memory_order_relaxed);
        uint64_t slowest = s.slowest.load(std::memory_order_relaxed);
        while (ours > slowest && !s.slowest.compare_exchange_weak(slowest, ours, std::memory_order_relaxed)) {
        }
        if (!(timedKinds & (1u << kind_))) {
            timedKinds |= 1u << kind_;
            s.threads.fetch_add(1, std::memory_order_relaxed);
        }
    }
    template <typename Call>
    decltype(auto) d3d12(Call&& call) {
        struct Add {
            HookClock* clock;
            int64_t at;
            ~Add() {
                if (clock->on_) clock->inD3d12_ += ticks() - at;
            }
        } add{this, on_ ? ticks() : 0};
        return call();
    }
    HookClock(const HookClock&) = delete;
    HookClock& operator=(const HookClock&) = delete;

  private:
    HookKind kind_;
    bool on_;
    int64_t start_;
    int64_t inD3d12_ = 0;
};

bool ensure_constants(ID3D12Device* d) {
    if (constantsVa.load(std::memory_order_acquire)) return true;
    AcquireSRWLockExclusive(&constantsLock);
    if (!constants && d) {
        Own own;
        const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC cd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     kFrames * kViewsPerFrame * kCbvBytes,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_NONE};
        uint8_t* mapped = nullptr;
        ComPtr<ID3D12Resource> made;
        HRESULT hr = d->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, IID_PPV_ARGS(&made));
        if (SUCCEEDED(hr)) hr = made->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        if (SUCCEEDED(hr)) {
            std::memset(
                mapped, 0,
                kFrames * kViewsPerFrame * kCbvBytes);  // every slot flag 0, no remap: the twin draws as the game
            constants = made;
            constantsMapped = mapped;
            constantsVa.store(made->GetGPUVirtualAddress(), std::memory_order_release);
        } else {
            logf("d3d12 multiview: our constants buffer refused (0x%08lx): twins never bound",
                 static_cast<unsigned long>(hr));
        }
    }
    ReleaseSRWLockExclusive(&constantsLock);
    return constantsVa.load(std::memory_order_acquire) != 0;
}

D3D12_GPU_VIRTUAL_ADDRESS cbv_at(uint32_t slot, bool focus) {
    const D3D12_GPU_VIRTUAL_ADDRESS va = constantsVa.load(std::memory_order_acquire);
    return va ? va + (slot * kViewsPerFrame + (focus ? 1 : 0)) * kCbvBytes : 0;
}
// An eye's own rows (per_eye_rows), flag 1; masks false: with no mask slot resolved (the eye masks).
D3D12_GPU_VIRTUAL_ADDRESS per_eye_cbv(uint32_t slot, int eye, bool masks = true) {
    const D3D12_GPU_VIRTUAL_ADDRESS va = constantsVa.load(std::memory_order_acquire);
    return va ? va + (slot * kViewsPerFrame + (masks ? 2 : 4) + eye) * kCbvBytes : 0;
}
// A mask producer's twin's rows for `eye`: no mask slot resolved, row 7.w `unmapped` (its eye-resolution bindings).
D3D12_GPU_VIRTUAL_ADDRESS per_eye_producer_cbv(uint32_t slot, int eye, uint32_t unmapped) {
    const D3D12_GPU_VIRTUAL_ADDRESS va = constantsVa.load(std::memory_order_acquire);
    const uint32_t at =
        6 + static_cast<uint32_t>(eye) * (1u << kMaskUnmappedPlaces) + (unmapped & ((1u << kMaskUnmappedPlaces) - 1));
    return va ? va + (slot * kViewsPerFrame + at) * kCbvBytes : 0;
}
// Flag 1 with no mask slot resolved (the stereo rows of per_eye_cbv(masks false)): the focus views read the eye masks.
D3D12_GPU_VIRTUAL_ADDRESS focus_no_masks_cbv(uint32_t slot) {
    const D3D12_GPU_VIRTUAL_ADDRESS va = constantsVa.load(std::memory_order_acquire);
    return va ? va + (slot * kViewsPerFrame + kRowFocusNoMasks) * kCbvBytes : 0;
}
D3D12_GPU_VIRTUAL_ADDRESS cbv(bool focus) {
    return cbv_at(frameSlot.load(std::memory_order_acquire), focus);
}

// ---- the original entries ----

using CommittedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                const D3D12_CLEAR_VALUE*, REFIID, void**);
using Committed1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID,
                                                 void**);
using Committed2Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device8*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID,
                                                 void**);
using Committed3Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device10*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                 const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT,
                                                 const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT32,
                                                 const DXGI_FORMAT*, REFIID, void**);
using PlacedFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*,
                                             D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using RootFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using GfxPsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using ComputePsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID,
                                                 void**);
using StreamPsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID,
                                                void**);
using LibGfxFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*,
                                             REFIID, void**);
using LibComputeFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR,
                                                 const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using LibStreamFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary1*, LPCWSTR,
                                                const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using RtvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using DsvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using SrvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
using UavFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*,
                                       const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescriptorsFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                   UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                   D3D12_DESCRIPTOR_HEAP_TYPE);
using CopySimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                              D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using CreateListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                                                 ID3D12PipelineState*, REFIID, void**);
using CreateList1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                  D3D12_COMMAND_LIST_FLAGS, REFIID, void**);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(List*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(List*);
using PsoFn = void(STDMETHODCALLTYPE*)(List*, ID3D12PipelineState*);
using RootSigFn = void(STDMETHODCALLTYPE*)(List*, ID3D12RootSignature*);
using ViewportsFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_VIEWPORT*);
using ScissorsFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_RECT*);
using OmFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE*);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(List*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT[4], UINT,
                                            const D3D12_RECT*);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(List*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT,
                                            const D3D12_RECT*);
using DrawFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, UINT);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, INT, UINT);
using IndirectFn = void(STDMETHODCALLTYPE*)(List*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64,
                                            ID3D12Resource*, UINT64);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, ID3D12Resource*);
using DispatchFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT);
using TableFn = void(STDMETHODCALLTYPE*)(List*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(List*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                              const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using HeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using BarrierFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_RESOURCE_BARRIER*);
using EnhancedBarrierFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*, UINT32, const D3D12_BARRIER_GROUP*);
using RenderPassFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, UINT,
                                              const D3D12_RENDER_PASS_RENDER_TARGET_DESC*,
                                              const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
using GetDescFn = D3D12_RESOURCE_DESC*(STDMETHODCALLTYPE*)(ID3D12Resource*, D3D12_RESOURCE_DESC*);
using GetDesc1Fn = D3D12_RESOURCE_DESC1*(STDMETHODCALLTYPE*)(ID3D12Resource2*, D3D12_RESOURCE_DESC1*);

CommittedFn committedOriginal;
Committed1Fn committed1Original;
Committed2Fn committed2Original;
Committed3Fn committed3Original;
PlacedFn placedOriginal;
RootFn rootOriginal;
GfxPsoFn gfxPsoOriginal;
ComputePsoFn computePsoOriginal;
StreamPsoFn streamPsoOriginal;
LibGfxFn libGfxOriginal;
LibComputeFn libComputeOriginal;
LibStreamFn libStreamOriginal;
RtvFn rtvOriginal;
DsvFn dsvOriginal;
SrvFn srvOriginal;
UavFn uavOriginal;
CopyDescriptorsFn copyDescriptorsOriginal;
CopySimpleFn copySimpleOriginal;
CreateListFn createListOriginal;
CreateList1Fn createList1Original;
ResetFn resetOriginal;
CloseFn closeOriginal;
PsoFn psoOriginal;
RootSigFn rootSigOriginal;
ViewportsFn viewportsOriginal;
ScissorsFn scissorsOriginal;
OmFn omOriginal;
ClearRtvFn clearRtvOriginal;
ClearDsvFn clearDsvOriginal;
DrawFn drawOriginal;
DrawIndexedFn drawIndexedOriginal;
IndirectFn indirectOriginal;
CopyResourceFn copyResourceOriginal;
DispatchFn dispatchOriginal;
RootSigFn computeRootSigOriginal;
TableFn gfxTableOriginal, computeTableOriginal;
CopyRegionFn copyRegionOriginal;
HeapFn heapOriginal;
BarrierFn barrierOriginal;
EnhancedBarrierFn enhancedBarrierOriginal;
RenderPassFn renderPassOriginal;

// ---- object lifetimes: a sentinel in the object's private data, released with it ----

// {6c1f0f6e-3b9a-4f1e-9c62-0d4b7a8e2f51}
constexpr GUID kSentinelGuid = {0x6c1f0f6e, 0x3b9a, 0x4f1e, {0x9c, 0x62, 0x0d, 0x4b, 0x7a, 0x8e, 0x2f, 0x51}};
void dropped(int kind, void* key, uint64_t generation);

class Sentinel final : public IUnknown {
  public:
    Sentinel(int kind, void* key, uint64_t generation) : kind_(kind), key_(key), generation_(generation) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = refs_.fetch_sub(1) - 1;
        if (!left) {
            dropped(kind_, key_, generation_);
            delete this;
        }
        return left;
    }

  private:
    std::atomic<ULONG> refs_{1};
    int kind_;
    void* key_;
    uint64_t generation_;
};
enum { kKindPipeline, kKindRoom, kKindHeap, kKindLive, kKindPerEye };

// {2b8f4c1a-7d3e-4a59-b6e0-9f1c2d3e4a5b}: a resource's liveness (F1b's remade views), beside a room texture's own
constexpr GUID kLiveGuid = {0x2b8f4c1a, 0x7d3e, 0x4a59, {0xb6, 0xe0, 0x9f, 0x1c, 0x2d, 0x3e, 0x4a, 0x5b}};
bool attach_sentinel(ID3D12Object* object, int kind, uint64_t generation) {
    auto* s = new Sentinel(kind, object, generation);
    // (it holds the sentinel from here)
    const bool ok = SUCCEEDED(object->SetPrivateDataInterface(kind == kKindLive ? kLiveGuid : kSentinelGuid, s));
    s->Release();
    return ok;
}

void erase_twin(ID3D12PipelineState* pso, uint64_t generation /* 0: any */) {
    std::shared_ptr<Twin> gone;
    AcquireSRWLockExclusive(&twinLock);
    if (const auto it = twins.find(pso);
        it != twins.end() && (!generation || (it->second && it->second->generation == generation))) {
        gone = std::move(it->second);
        twins.erase(it);
    }
    ReleaseSRWLockExclusive(&twinLock);
    if (gone) {
        if (ID3D12PipelineState* t = gone->pso.exchange(nullptr)) {
            t->Release();  // (the game released its own: the lists that used both are done with them)
            bump(kTwinsDropped);
        }
        if (ID3D12PipelineState* t = gone->flagPso.exchange(nullptr)) t->Release();
    }
}

void forget_closed(ID3D12Resource* r);
void forget_stereo_write(ID3D12Resource* r);
void erase_room(ID3D12Resource* r, uint64_t generation /* 0: any */) {
    bool erased = false;
    AcquireSRWLockExclusive(&roomLock);
    if (const auto it = rooms.find(r); it != rooms.end() && (!generation || it->second.generation == generation)) {
        roomBytes.fetch_sub(it->second.bytes);
        roomSliceBytes.fetch_sub(it->second.slice);
        roomsLive.fetch_sub(1);
        rooms.erase(it);
        erased = true;
    }
    ReleaseSRWLockExclusive(&roomLock);
    if (!erased) return;
    AcquireSRWLockExclusive(&viewLock);
    for (auto it = views.begin(); it != views.end();) it = it->second.resource == r ? views.erase(it) : std::next(it);
    ReleaseSRWLockExclusive(&viewLock);
    forget_closed(r);
    forget_freshness(r);
    forget_stereo_write(r);
    bump(kRoomsDropped);
}

void forget_heap(ID3D12DescriptorHeap* heap, uint64_t generation);
void forget_live(ID3D12Resource* r);
void erase_per_eye(ID3D12PipelineState* pso, uint64_t generation);
void dropped(int kind, void* key, uint64_t generation) {
    if (kind == kKindPipeline)
        erase_twin(static_cast<ID3D12PipelineState*>(key), generation);
    else if (kind == kKindRoom)
        erase_room(static_cast<ID3D12Resource*>(key), generation);
    else if (kind == kKindHeap)
        forget_heap(static_cast<ID3D12DescriptorHeap*>(key), generation);
    else if (kind == kKindPerEye)
        erase_per_eye(static_cast<ID3D12PipelineState*>(key), generation);
    else
        forget_live(static_cast<ID3D12Resource*>(key));
}

// ---- GetDesc on a room texture: one layer to every caller but the runtime ----

struct DescClass {
    ObjectVtable vtable;
    GetDescFn getDesc = nullptr;  // this class's own entries
    GetDesc1Fn getDesc1 = nullptr;
};
DescClass descClasses[4];
SRWLOCK descLock = SRWLOCK_INIT;

const DescClass* class_of(void* self) {
    void* const* vt = *static_cast<void* const* const*>(self);
    for (const DescClass& c : descClasses)
        if (c.vtable.copy() == vt) return &c;
    return nullptr;
}

// The D3D12 runtime reads a resource's desc through its vtable (WARP, 2026-12-15: a one-layer answer to it made our
// slice-1 views invalid and removed the device): its own modules get the real desc, every other caller (the game, NGX)
// one layer. Each other module is logged once.
SRWLOCK callerLock = SRWLOCK_INIT;
std::unordered_map<HMODULE, bool> callerIsRuntime;
bool runtime_module(void* address, bool logIt) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(address), &m))
        return false;
    AcquireSRWLockShared(&callerLock);
    const auto it = callerIsRuntime.find(m);
    const int known = it == callerIsRuntime.end() ? -1 : it->second ? 1 : 0;
    ReleaseSRWLockShared(&callerLock);
    if (known >= 0) return known == 1;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    const bool runtime = _wcsicmp(name, L"d3d12.dll") == 0 || _wcsicmp(name, L"D3D12Core.dll") == 0 ||
                         _wcsicmp(name, L"d3d12SDKLayers.dll") == 0 || _wcsicmp(name, L"dxgi.dll") == 0;
    AcquireSRWLockExclusive(&callerLock);
    callerIsRuntime[m] = runtime;
    ReleaseSRWLockExclusive(&callerLock);
    if (logIt)
        logf("d3d12 multiview: GetDesc of a room texture asked by %ls: %s", name,
             runtime ? "the runtime's own: its real two layers" : "answered one layer, as the game made it");
    return runtime;
}

D3D12_RESOURCE_DESC* STDMETHODCALLTYPE getDescHook(ID3D12Resource* self, D3D12_RESOURCE_DESC* out) {
    const DescClass* c = class_of(self);
    if (!c || !c->getDesc) {  // (never: the hook is only in the copies it was installed in; not our own entry again)
        std::memset(out, 0, sizeof(*out));
        return out;
    }
    D3D12_RESOURCE_DESC* r = c->getDesc(self, out);
    if (r && !wantRealDesc && room_of(self) && !runtime_module(_ReturnAddress(), true)) r->DepthOrArraySize = 1;
    return r;
}
D3D12_RESOURCE_DESC1* STDMETHODCALLTYPE getDesc1Hook(ID3D12Resource2* self, D3D12_RESOURCE_DESC1* out) {
    const DescClass* c = class_of(self);
    if (!c || !c->getDesc1) {  // (never: the hook is only in classes it was installed for)
        std::memset(out, 0, sizeof(*out));
        return out;
    }
    D3D12_RESOURCE_DESC1* r = c->getDesc1(self, out);
    if (r && !wantRealDesc && room_of(static_cast<ID3D12Resource*>(self)) && !runtime_module(_ReturnAddress(), true))
        r->DepthOrArraySize = 1;
    return r;
}

void report_one_slice(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&descLock);
    bool done = false;
    for (DescClass& c : descClasses)
        if (c.vtable.own() && c.vtable.adopt(r)) {
            done = true;
            break;
        }
    if (!done) {
        for (DescClass& c : descClasses) {
            if (c.vtable.own()) continue;
            ComPtr<ID3D12Resource2> r2;
            const bool two = SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&r2))) && r2.Get() == static_cast<void*>(r);
            void* d0 = nullptr;
            void* d1 = nullptr;
            done =
                two ? c.vtable.install(r, simqvfr_slot_ResourceSlots(),
                                       {{simqvfr_slot_ResourceGetDesc(), reinterpret_cast<void*>(&getDescHook), &d0},
                                        {simqvfr_slot_ResourceGetDesc1(), reinterpret_cast<void*>(&getDesc1Hook), &d1}})
                    : c.vtable.install(r, simqvfr_slot_ResourceGetDesc() + 1,
                                       {{simqvfr_slot_ResourceGetDesc(), reinterpret_cast<void*>(&getDescHook), &d0}});
            if (done) {
                c.getDesc = reinterpret_cast<GetDescFn>(d0);
                c.getDesc1 = reinterpret_cast<GetDesc1Fn>(d1);
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&descLock);
    if (!done && say(kSayGetDesc, 4))
        logf(
            "d3d12 multiview: room texture %p: its GetDesc not narrowed to one layer (a fifth resource class, or its "
            "vtable "
            "unreadable): it answers 2 layers",
            static_cast<void*>(r));
}

// The resource's own desc (two layers for a room texture), past our narrowing.
D3D12_RESOURCE_DESC real_desc(ID3D12Resource* r) {
    wantRealDesc = true;
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    wantRealDesc = false;
    return d;
}

// ---- safe validation (Options::validate): each copy, resolve, view and barrier of ours checked against the real desc
// before it is issued; one past the resource is refused and logged once per site (the debug layer isn't there in a
// player's run, and the driver takes such a call as it is). ----

enum Site {
    kSiteSliceCopy,     // copyRegionHook: the game's copy between room textures made for slice 1
    kSiteSliceResolve,  // resolveHook: ... its resolve
    kSiteNarrowCopy,    // copyResourceHook: CopyResource between a room texture and another, per mip of slice 0
    kSiteDebugCopy,     // debug_copy: slice 1's focus views into our raw copy (copy or resolve)
    kSiteVeil,          // resample_veil: its SRV / UAV of the veil and ours, its barriers
    kSiteRemake,        // remake_descriptor: a view of the game's remade in our heap tail
    kSiteHandBack,      // write_focus: our upscaled focus view into slice 1
    kSiteHandTexture,   // hand_texture: ours into the texture standing for the game's output
    kSiteProbe,         // probe_before / probe_after: slice copies into our buffers
    kSiteFocusCopy,     // focus_copy: a focus view out of slice 1 (through our depth stage)
    kSiteMirror,        // barrierHook: a transition mirrored to slice 1
    kSiteSliceFill,     // fill_slice1: a stale slice 1 filled from its lineage's (copy or resolve)
    kSites
};
const char* const kSiteNames[kSites] = {
    "slice copy", "slice resolve",     "narrowed CopyResource", "debug copy", "veil resample",    "remade view",
    "hand-back",  "hand-back texture", "slice probe",           "focus copy", "mirrored barrier", "slice fill"};
std::atomic<bool> siteSaid[kSites] = {};
std::atomic<uint64_t> validateTicks{0}, validated{0}, validateRefused{0};  // (not mv12::Count: the ABI mirrors it)
bool is_typeless(DXGI_FORMAT f);

struct ValidateClock {  // (its cost, logged each second)
    int64_t t0 = ticks();
    ~ValidateClock() { validateTicks.fetch_add(static_cast<uint64_t>(ticks() - t0), std::memory_order_relaxed); }
};
bool refused(Site site, const char* why, const char* what) {
    validated.fetch_add(1, std::memory_order_relaxed);
    if (!why) return false;
    validateRefused.fetch_add(1, std::memory_order_relaxed);
    if (!siteSaid[site].exchange(true))
        logf("d3d12 multiview: validate: %s refused (%s): %s; not issued (later refusals here counted, not logged)",
             kSiteNames[site], why, what);
    return true;
}
std::string desc_text(ID3D12Resource* r, const D3D12_RESOURCE_DESC& d, UINT sub) {
    char t[192];
    std::snprintf(t, sizeof(t), "%p %llux%u x%u fmt %d %u mip(s) %u sample(s) flags 0x%x sub %u", static_cast<void*>(r),
                  static_cast<unsigned long long>(d.Width), d.Height, d.DepthOrArraySize, static_cast<int>(d.Format),
                  d.MipLevels, d.SampleDesc.Count, static_cast<unsigned>(d.Flags), sub);
    return t;
}
// True: the copy may be issued (or validation is off).
bool safe_copy(Site site, const D3D12_TEXTURE_COPY_LOCATION& dst, UINT x, UINT y, UINT z,
               const D3D12_TEXTURE_COPY_LOCATION& src, const D3D12_BOX* box) {
    if (!opts.validate) return true;
    ValidateClock clock;
    if (!dst.pResource || !src.pResource || src.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        return !refused(site, "a copy without both resources, or from a footprint", "-");
    const D3D12_RESOURCE_DESC dd = real_desc(dst.pResource), sd = real_desc(src.pResource);
    const char* why = dst.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
                          ? copy_fault(dd, dst.SubresourceIndex, x, y, z, sd, src.SubresourceIndex, box)
                          : footprint_fault(dd, dst.PlacedFootprint, x, y, sd, src.SubresourceIndex, box);
    if (!why) return !refused(site, nullptr, nullptr);
    char what[640];
    std::snprintf(
        what, sizeof(what), "from %s box %s into %s at %u,%u",
        desc_text(src.pResource, sd, src.SubresourceIndex).c_str(),
        box ? (std::to_string(box->left) + "," + std::to_string(box->top) + "-" + std::to_string(box->right) + "," +
               std::to_string(box->bottom))
                  .c_str()
            : "whole",
        desc_text(dst.pResource, dd, dst.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? dst.SubresourceIndex : 0)
            .c_str(),
        x, y);
    return !refused(site, why, what);
}
bool safe_resolve(Site site, ID3D12Resource* dst, UINT dstSub, ID3D12Resource* src, UINT srcSub, DXGI_FORMAT f) {
    if (!opts.validate) return true;
    ValidateClock clock;
    const D3D12_RESOURCE_DESC dd = real_desc(dst), sd = real_desc(src);
    const char* why = resolve_fault(dd, dstSub, sd, srcSub, f);
    if (!why) return !refused(site, nullptr, nullptr);
    const std::string what = "from " + desc_text(src, sd, srcSub) + " into " + desc_text(dst, dd, dstSub) + " fmt " +
                             std::to_string(static_cast<int>(f));
    return !refused(site, why, what.c_str());
}
bool safe_srv(Site site, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* v) {
    if (!opts.validate || !r) return true;
    ValidateClock clock;
    const D3D12_RESOURCE_DESC d = real_desc(r);
    const char* why = srv_fault(&d, v, is_typeless(d.Format));
    if (!why) return !refused(site, nullptr, nullptr);
    const std::string what = "an SRV (dimension " + std::to_string(v ? static_cast<int>(v->ViewDimension) : -1) +
                             ", fmt " + std::to_string(v ? static_cast<int>(v->Format) : -1) + ") of " +
                             desc_text(r, d, 0);
    return !refused(site, why, what.c_str());
}
bool safe_uav(Site site, ID3D12Resource* r, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v) {
    if (!opts.validate || !r) return true;
    ValidateClock clock;
    const D3D12_RESOURCE_DESC d = real_desc(r);
    const char* why = uav_fault(&d, v, is_typeless(d.Format));
    if (!why) return !refused(site, nullptr, nullptr);
    const std::string what = "a UAV (dimension " + std::to_string(v ? static_cast<int>(v->ViewDimension) : -1) +
                             ", fmt " + std::to_string(v ? static_cast<int>(v->Format) : -1) + ") of " +
                             desc_text(r, d, 0);
    return !refused(site, why, what.c_str());
}
// Each transition's subresource within its resource (n barriers).
bool safe_barriers(Site site, const D3D12_RESOURCE_BARRIER* b, size_t n) {
    if (!opts.validate) return true;
    ValidateClock clock;
    for (size_t i = 0; i < n; ++i) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !b[i].Transition.pResource) continue;
        const D3D12_RESOURCE_DESC d = real_desc(b[i].Transition.pResource);
        if (const char* why = barrier_fault(d, b[i].Transition.Subresource))
            return !refused(site, why, desc_text(b[i].Transition.pResource, d, b[i].Transition.Subresource).c_str());
    }
    return !refused(site, nullptr, nullptr);
}

// ---- the video memory guard (Options::vramGuardPercent): fail safe before the process's video memory gets tight ----

SRWLOCK memoryLock = SRWLOCK_INIT;
ComPtr<IDXGIAdapter3> memoryAdapter;  // under memoryLock: the game's adapter (its LUID), found at the first query
HANDLE budgetEvent = nullptr;         // the OS's budget-change notification on it, when it gives one
std::atomic<uint64_t> vramTestUsage{0}, vramTestBudget{0};  // the tests' figures (budget 0: the adapter's)
std::atomic<uint64_t> vramRefused{0};                       // things of ours the guard left out
std::atomic<uint32_t> vramSaid{0};                          // one bit a VramWhat: logged once
std::atomic<uint64_t> vramMade[16] = {};                    // bytes of ours made through the guard, by VramWhat
VramGuard vramGuard;                                        // (vram_frame's thread only)
double vramRestoreMs = 10000;                               // (the tests: a shorter restore)

enum VramWhat : uint32_t {
    kVramRoom,
    kVramVeil,
    kVramHand,
    kVramProbe,
    kVramDebugRaw,
    kVramDebugImage,
    kVramDepthStage,
    kVramTail,
    kVramFinal,
    kVramArgRing,
    kVramAa,
    kVramMask,
    kVramDisplayTail,
    kVramCull
};
constexpr const char* kVramNames[] = {"a room texture's second slice",
                                      "a veil texture",
                                      "a hand-back texture",
                                      "the slice probe's buffers",
                                      "the debug copy texture",
                                      "the debug image",
                                      "a depth stage (DLSS copy)",
                                      "the heap tail",
                                      "the final pass's texture",
                                      "the ExecuteIndirect argument ring",
                                      "a focus AA texture",
                                      "a focus screen mask texture",
                                      "a display tail texture",
                                      "focus culling's buffers"};
constexpr const char* kVramThen[] = {"the texture made as the game asked (no room, its passes get no focus views)",
                                     "its pass kept single",
                                     "the focus view not handed back",
                                     "no probe",
                                     "no debug copy",
                                     "no debug image",
                                     "the focus view not copied out",
                                     "the heap made as asked, its passes stay single",
                                     "the final pass kept single",
                                     "stereo ExecuteIndirects left as the game made them (eyes only)",
                                     "that focus view not anti-aliased",
                                     "the mask's focus views read the eye mask",
                                     "the display tail not drawn (the final pass kept single)",
                                     "focus culling not run (the focus views drawn from the eyes' culling)"};

// Bytes of ours let go (or a creation that failed): out of the count, never below 0 (what was made with the guard off
// was never counted).
void vram_unmade(uint32_t what, uint64_t bytes) {
    uint64_t have = vramMade[what].load(std::memory_order_relaxed);
    while (!vramMade[what].compare_exchange_weak(have, vram_less(have, bytes), std::memory_order_relaxed)) {
    }
}

// The process's local video memory (usage, budget) on `d`'s adapter. False: not known (the guard then allows).
bool memory_info(ID3D12Device* d, DXGI_QUERY_VIDEO_MEMORY_INFO& local) {
    if (const uint64_t b = vramTestBudget.load()) {
        local = {};
        local.Budget = b;
        local.CurrentUsage = vramTestUsage.load();
        return true;
    }
    ComPtr<IDXGIAdapter3> a;
    AcquireSRWLockShared(&memoryLock);
    a = memoryAdapter;
    ReleaseSRWLockShared(&memoryLock);
    if (!a && d) {
        ComPtr<IDXGIFactory4> f;
        ComPtr<IDXGIAdapter3> found;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->EnumAdapterByLuid(d->GetAdapterLuid(), IID_PPV_ARGS(&found)))) {
            AcquireSRWLockExclusive(&memoryLock);
            bool first = false;
            if (!memoryAdapter) {
                memoryAdapter = found;
                first = true;
                DWORD cookie = 0;
                budgetEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (budgetEvent &&
                    FAILED(memoryAdapter->RegisterVideoMemoryBudgetChangeNotificationEvent(budgetEvent, &cookie))) {
                    CloseHandle(budgetEvent);
                    budgetEvent = nullptr;
                }
            }
            a = memoryAdapter;
            const bool notified = budgetEvent != nullptr;
            ReleaseSRWLockExclusive(&memoryLock);
            if (first)
                logf("d3d12 multiview: memory guard: the game's adapter found; the OS's budget-change notification %s",
                     notified ? "registered (checked each frame)" : "not given (usage checked each frame only)");
        }
    }
    return a && SUCCEEDED(a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local));
}

// The bytes `desc` takes on `d` (0 when the device can't size it: D3D12 then decides).
uint64_t alloc_bytes(ID3D12Device* d, const D3D12_RESOURCE_DESC& desc) {
    const uint64_t b = d ? d->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes : 0;
    return b == UINT64_MAX ? 0 : b;
}

// Something of ours of `extra` bytes: made only while the process's usage plus it stays under the guard (and no frame
// went past it). Refused: logged once for each kind, and the caller goes on as the game asked.
bool vram_room_for(ID3D12Device* d, uint64_t extra, VramWhat what) {
    const uint32_t pct = opts.vramGuardPercent;
    if (!pct) return true;
    DXGI_QUERY_VIDEO_MEMORY_INFO m{};
    const bool known = memory_info(d, m);
    if (!vramOver.load(std::memory_order_relaxed) && (!known || vram_allows(m.CurrentUsage, m.Budget, extra, pct))) {
        vramMade[what].fetch_add(extra, std::memory_order_relaxed);
        return true;
    }
    vramRefused.fetch_add(1);
    if (!(vramSaid.fetch_or(1u << what) & (1u << what)))
        logf(
            "d3d12 multiview: memory: %s (%llu MB) not made: the process uses %llu of %llu MB (budget), the guard %u%% "
            "allows %llu MB%s: %s",
            kVramNames[what], static_cast<unsigned long long>(extra >> 20),
            static_cast<unsigned long long>(m.CurrentUsage >> 20), static_cast<unsigned long long>(m.Budget >> 20), pct,
            static_cast<unsigned long long>(vram_guard_bytes(m.Budget, pct) >> 20),
            vramOver.load() ? " (shedding: over the OS's budget a while)" : "", kVramThen[what]);
    return false;
}

// ---- the room: creations ----

// One eye of the atlas: the size the mod gave, else the size the core last offered the game.
void eye_size(uint32_t& w, uint32_t& h) {
    w = opts.eyeW;
    h = opts.eyeH;
    if (!w || !h) widen::offered(w, h);
}

// A creation gets the room: the eye atlas's size (room_verdict), a heap of its own that isn't shared, made by the game
// (not by the runtime for a swap chain, not by us).
template <typename Desc>
bool room_wanted(const Desc* desc, D3D12_HEAP_FLAGS heapFlags, void* caller) {
    if (!hooked.load(std::memory_order_relaxed) || failed.load(std::memory_order_relaxed) || ownCalls || !desc ||
        !opts.rooms)
        return false;
    uint32_t w, h;
    eye_size(w, h);
    if (!w || room_verdict(*reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), 2 * w, h, opts.roomsExtra) !=
                  RoomVerdict::kRoom)
        return false;
    if (heapFlags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)) {
        if (say(kSayShared, 4))
            log_line("d3d12 multiview: an eye-atlas texture in a shared heap: left as made (no room)");
        return false;
    }
    if (runtime_module(caller, false)) {
        if (say(kSayRuntime, 4))
            log_line("d3d12 multiview: an eye-atlas texture made by the runtime (a swap chain's): left as made");
        return false;
    }
    return true;
}

void note_live(void* object);
void forget_book_entry(const void* r);  // (focus_aa's book: below)
// (focus_aa's triggers) each resource as it was made: its initial state, whether its state decays, and the submission
// count then. A texture no followed list ever moved and no unfollowed list could have stays in its initial state.
struct Created {
    uint32_t state = 0;
    bool simultaneous = false;
    uint64_t seq = 0;
};
SRWLOCK createdLock = SRWLOCK_INIT;
std::unordered_map<const void*, Created> created;             // under createdLock
std::unordered_set<const void*> enhancedNamed;                // textures an enhanced barrier named (createdLock)
std::atomic<uint64_t> aaSubmitSeqNow{0}, aaUnfollowedSeq{0};  // (note_submitted: the last unfollowed list's)
bool aa_auto();
void note_created(void* out, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
    if (!out || !aa_auto()) return;
    Created c;
    c.state = static_cast<uint32_t>(state);
    c.simultaneous = (flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
    c.seq = aaSubmitSeqNow.load(std::memory_order_relaxed);
    AcquireSRWLockExclusive(&createdLock);
    created[out] = c;
    enhancedNamed.erase(out);
    ReleaseSRWLockExclusive(&createdLock);
}
bool created_of(const void* r, Created& out, bool& enhanced) {
    AcquireSRWLockShared(&createdLock);
    const auto it = created.find(r);
    const bool found = it != created.end();
    if (found) out = it->second;
    enhanced = enhancedNamed.count(r) != 0;
    ReleaseSRWLockShared(&createdLock);
    return found;
}
void forget_address(void* out) {  // a resource made at an address a room texture had (its sentinel should have gone)
    if (!out) return;
    if (aa_auto()) {
        AcquireSRWLockExclusive(&createdLock);
        created.erase(out);
        enhancedNamed.erase(out);
        ReleaseSRWLockExclusive(&createdLock);
    }
    forget_book_entry(out);  // (a new resource at an old one's address: none of the old one's states)
    erase_room(static_cast<ID3D12Resource*>(out), 0);
    note_live(out);
}

void note_room(void* object, const D3D12_RESOURCE_DESC& d, const char* how) {
    auto* r = static_cast<ID3D12Resource*>(object);
    const uint64_t generation = roomGeneration.fetch_add(1) + 1;
    // The mips as made: MipLevels 0 asks the whole chain, and every slice-1 subresource index counts them.
    const D3D12_RESOURCE_DESC real = real_desc(r);
    const uint32_t mips = mip_count(real);
    uint64_t bytes = 0, one = 0;
    {
        ComPtr<ID3D12Device> dev;
        D3D12_RESOURCE_DESC asked = real;
        asked.DepthOrArraySize = 1;
        if (SUCCEEDED(r->GetDevice(IID_PPV_ARGS(&dev)))) {
            bytes = dev->GetResourceAllocationInfo(0, 1, &real).SizeInBytes;
            one = dev->GetResourceAllocationInfo(0, 1, &asked).SizeInBytes;
        }
    }
    const uint64_t slice = bytes > one ? bytes - one : 0;
    AcquireSRWLockExclusive(&roomLock);
    if (const auto old = rooms.find(r); old != rooms.end()) {
        roomBytes.fetch_sub(old->second.bytes);
        roomSliceBytes.fetch_sub(old->second.slice);
        roomsLive.fetch_sub(1);
    }
    rooms[r] = {d.Format, mips, d.SampleDesc.Count, generation, bytes, slice};
    roomBytes.fetch_add(bytes);
    roomSliceBytes.fetch_add(slice);
    roomsLive.fetch_add(1);
    ReleaseSRWLockExclusive(&roomLock);
    if (!attach_sentinel(r, kKindRoom, generation) && say(kSayDropped, 4))
        logf("d3d12 multiview: room texture %p: its lifetime can't be followed (private data refused)", object);
    report_one_slice(r);
    bump(kRoomTextures);
    if (say(kSayRoom, 32))
        logf(
            "d3d12 multiview: room texture %p (%s) %llux%u fmt %d samples %u mips %u (asked %u) flags 0x%x (%s), %llu "
            "MB both slices: made with a second array slice for the focus views",
            object, how, static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
            d.SampleDesc.Count, mips, d.MipLevels, static_cast<unsigned>(d.Flags), room_flags_name(d.Flags),
            static_cast<unsigned long long>(bytes >> 20));
}

template <typename Desc, typename Make>
HRESULT make_resource(ID3D12Device* dev, const Desc* desc, D3D12_HEAP_FLAGS heapFlags, void* caller, void** out,
                      const char* how, Make make) {
    bool room = room_wanted(desc, heapFlags, caller);
    Desc wide = room ? *desc : Desc{};
    wide.DepthOrArraySize = 2;
    if (room && opts.vramGuardPercent) {  // the second slice's bytes: the wide texture's less the one asked
        const uint64_t w = alloc_bytes(dev, *reinterpret_cast<const D3D12_RESOURCE_DESC*>(&wide)),
                       a = alloc_bytes(dev, *reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc));
        room = vram_room_for(dev, w > a ? w - a : 0, kVramRoom);
    }
    if (!room) {
        const HRESULT hr = make(desc);
        if (SUCCEEDED(hr) && out) forget_address(*out);
        return hr;
    }
    HRESULT hr = make(&wide);
    if (SUCCEEDED(hr) && out && *out) {
        forget_address(*out);
        note_room(*out, *reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc), how);
        return hr;
    }
    if (say(kSayRoomFail, 8))
        logf(
            "d3d12 multiview: a room texture %llux%u fmt %d refused by D3D12 (0x%08lx): made as asked, its passes get "
            "no focus views",
            static_cast<unsigned long long>(desc->Width), desc->Height, static_cast<int>(desc->Format),
            static_cast<unsigned long>(hr));
    hr = make(desc);
    if (SUCCEEDED(hr) && out) forget_address(*out);
    return hr;
}

HRESULT STDMETHODCALLTYPE committedHook(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                        const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                        const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    HookClock clock(kHookResources);
    const HRESULT hr =
        make_resource(d, desc, hf, _ReturnAddress(), out, "committed", [&](const D3D12_RESOURCE_DESC* x) {
            return clock.d3d12([&] { return committedOriginal(d, hp, hf, x, s, cv, riid, out); });
        });
    if (SUCCEEDED(hr) && out && desc) note_created(*out, s, desc->Flags);
    return hr;
}
HRESULT STDMETHODCALLTYPE committed1Hook(ID3D12Device4* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out) {
    HookClock clock(kHookResources);
    const HRESULT hr =
        make_resource(d, desc, hf, _ReturnAddress(), out, "committed1", [&](const D3D12_RESOURCE_DESC* x) {
            return clock.d3d12([&] { return committed1Original(d, hp, hf, x, s, cv, ps, riid, out); });
        });
    if (SUCCEEDED(hr) && out && desc) note_created(*out, s, desc->Flags);
    return hr;
}
HRESULT STDMETHODCALLTYPE committed2Hook(ID3D12Device8* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES s,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, REFIID riid,
                                         void** out) {
    HookClock clock(kHookResources);
    const HRESULT hr =
        make_resource(d, desc, hf, _ReturnAddress(), out, "committed2", [&](const D3D12_RESOURCE_DESC1* x) {
            return clock.d3d12([&] { return committed2Original(d, hp, hf, x, s, cv, ps, riid, out); });
        });
    if (SUCCEEDED(hr) && out && desc) note_created(*out, s, desc->Flags);
    return hr;
}
HRESULT STDMETHODCALLTYPE committed3Hook(ID3D12Device10* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf,
                                         const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT layout,
                                         const D3D12_CLEAR_VALUE* cv, ID3D12ProtectedResourceSession* ps, UINT32 nf,
                                         const DXGI_FORMAT* formats, REFIID riid, void** out) {
    HookClock clock(kHookResources);
    return make_resource(d, desc, hf, _ReturnAddress(), out, "committed3", [&](const D3D12_RESOURCE_DESC1* x) {
        return clock.d3d12([&] { return committed3Original(d, hp, hf, x, layout, cv, ps, nf, formats, riid, out); });
    });
}
HRESULT STDMETHODCALLTYPE placedHook(ID3D12Device* d, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
                                     D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** out) {
    HookClock clock(kHookResources);
    const HRESULT hr = clock.d3d12([&] { return placedOriginal(d, heap, offset, desc, s, cv, riid, out); });
    if (SUCCEEDED(hr) && out) forget_address(*out);
    if (SUCCEEDED(hr) && out && desc) note_created(*out, s, desc->Flags);
    if (SUCCEEDED(hr) && room_wanted(desc, D3D12_HEAP_FLAG_NONE, _ReturnAddress()) && say(kSayPlaced, 8))
        logf(
            "d3d12 multiview: an eye-atlas texture placed in a heap (%llux%u fmt %d): left as made (no room), its "
            "passes get "
            "no focus views",
            static_cast<unsigned long long>(desc->Width), desc->Height, static_cast<int>(desc->Format));
    return hr;
}

// ---- view records: what each CBV/SRV/UAV descriptor the game writes names (the census; F1b remakes its tables) ----

// A view as the game made it: the resource (no reference: a released one leaves a stale pointer, never called through
// unless its liveness says so), its full desc, and the resource's size and format when the view was made. Interned:
// a heap slot holds the id of its view (4 bytes a slot: ACE's 999,424-slot heap costs 4 MB).
struct ViewRec {
    ID3D12Resource* resource = nullptr;
    ID3D12Resource* counter = nullptr;
    uint8_t kind = 0;  // 1 SRV, 2 UAV, 3 CBV
    uint8_t hasDesc = 0;
    uint16_t mips = 0;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    uint32_t samples = 0;  // the resource's when the view was made (a stale record told from the live one)
    union {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
    };
};
// (the census's name for what it reads of one)
using DescRecord = ViewRec;

SRWLOCK poolLock = SRWLOCK_INIT;
std::vector<ViewRec> pool(1);                      // id 0: nothing recorded
std::unordered_map<uint64_t, uint32_t> poolIndex;  // the record's bytes' hash -> id
constexpr size_t kPoolMost = 4u << 20;             // ids past it aren't given (the slot then reads unrecorded)
std::atomic<bool> poolFullSaid{false};

uint64_t rec_hash(const ViewRec& r) {
    uint64_t h = 14695981039346656037ull;
    const auto* p = reinterpret_cast<const uint8_t*>(&r);
    for (size_t i = 0; i < sizeof(r); ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
uint32_t intern(const ViewRec& r) {
    const uint64_t h = rec_hash(r);
    AcquireSRWLockShared(&poolLock);
    if (const auto it = poolIndex.find(h);
        it != poolIndex.end() && std::memcmp(&pool[it->second], &r, sizeof(r)) == 0) {
        const uint32_t id = it->second;
        ReleaseSRWLockShared(&poolLock);
        return id;
    }
    ReleaseSRWLockShared(&poolLock);
    AcquireSRWLockExclusive(&poolLock);
    uint32_t id = 0;
    if (const auto it = poolIndex.find(h);
        it != poolIndex.end() && std::memcmp(&pool[it->second], &r, sizeof(r)) == 0) {
        id = it->second;
    } else if (pool.size() < kPoolMost) {
        id = static_cast<uint32_t>(pool.size());
        pool.push_back(r);
        poolIndex[h] = id;  // (a hash shared by two records: the later one indexed, both kept)
    }
    ReleaseSRWLockExclusive(&poolLock);
    if (!id && !poolFullSaid.exchange(true))
        logf("d3d12 multiview: view records full (%zu distinct views): later ones read as not recorded", kPoolMost);
    return id;
}
bool rec_of(uint32_t id, ViewRec& out) {
    if (!id) return false;
    AcquireSRWLockShared(&poolLock);
    const bool ok = id < pool.size();
    if (ok) out = pool[id];
    ReleaseSRWLockShared(&poolLock);
    return ok;
}

// The game's CBV/SRV/UAV heaps, each slot's view id; a shader-visible one also each slot's origin (the CPU-heap slot it
// was copied from: our tables copy the bytes from there, never reading the shader-visible heap, which D3D12 forbids).
struct HeapRec {
    ID3D12DescriptorHeap* heap = nullptr;  // (identity only)
    SIZE_T cpu = 0;
    UINT64 gpu = 0;
    UINT count = 0, step = 0;  // the slots the game asked for
    bool visible = false;
    uint32_t tail = 0;  // our slots after the game's (a grown shader-visible heap: F1b's remade tables)
    uint32_t maskAt = UINT32_MAX;  // focus screen masks: our tables' first slot (the tail's last kFrames x 8), or none
    uint32_t cullAt = UINT32_MAX, cullN = 0;  // focus culling's fixed view slots (before the masks'), or none
    uint64_t generation = 0;
    std::unique_ptr<std::atomic<uint32_t>[]> ids;
    std::unique_ptr<std::atomic<SIZE_T>[]> origin;
    std::mutex ringLock;
    DescriptorRing ring;
};
SRWLOCK descRecordLock = SRWLOCK_INIT;           // the heap list
std::vector<std::shared_ptr<HeapRec>> recHeaps;  // by CPU start
std::atomic<uint64_t> heapGeneration{0};
std::atomic<uint64_t> descCopied{0}, descUntracked{0};
std::atomic<bool> recording{false};  // the census or a stage is on: views and copies recorded
std::atomic<UINT> viewStep{0};       // a CBV/SRV/UAV descriptor's size on the game's device
// What the always-on recording costs on the game's threads (logged each second): views recorded (the intern), and
// barriers noted in a list's state map (F1b), with their QPC ticks.
std::atomic<uint64_t> recViews{0}, recViewTicks{0}, recBarriers{0}, recBarrierTicks{0};

std::shared_ptr<HeapRec> heap_at_cpu(SIZE_T cpu, UINT& index) {
    AcquireSRWLockShared(&descRecordLock);
    std::shared_ptr<HeapRec> found;
    auto it = std::upper_bound(recHeaps.begin(), recHeaps.end(), cpu,
                               [](SIZE_T v, const std::shared_ptr<HeapRec>& h) { return v < h->cpu; });
    if (it != recHeaps.begin()) {
        const auto& h = *std::prev(it);
        if (cpu >= h->cpu && cpu < h->cpu + static_cast<SIZE_T>(h->count) * h->step) {
            found = h;
            index = static_cast<UINT>((cpu - h->cpu) / h->step);
        }
    }
    ReleaseSRWLockShared(&descRecordLock);
    return found;
}
std::shared_ptr<HeapRec> heap_at_gpu(UINT64 gpu, UINT& index) {
    AcquireSRWLockShared(&descRecordLock);
    std::shared_ptr<HeapRec> found;
    for (const auto& h : recHeaps)
        if (h->visible && gpu >= h->gpu && gpu < h->gpu + static_cast<UINT64>(h->count) * h->step) {
            found = h;
            index = static_cast<UINT>((gpu - h->gpu) / h->step);
            break;
        }
    ReleaseSRWLockShared(&descRecordLock);
    return found;
}
void forget_grown(ID3D12DescriptorHeap* heap);
void forget_heap(ID3D12DescriptorHeap* heap, uint64_t generation) {
    AcquireSRWLockExclusive(&descRecordLock);
    const auto gone = std::remove_if(recHeaps.begin(), recHeaps.end(), [&](const auto& h) {
        return h->heap == heap && (!generation || h->generation == generation);
    });
    const bool any = gone != recHeaps.end();
    recHeaps.erase(gone, recHeaps.end());
    ReleaseSRWLockExclusive(&descRecordLock);
    if (any) forget_grown(heap);
}

// Resources alive now (made through our hooks, a sentinel each): a view of one may be made again in our tables.
SRWLOCK liveLock = SRWLOCK_INIT;
std::unordered_set<ID3D12Resource*> live;
bool is_live(ID3D12Resource* r) {
    AcquireSRWLockShared(&liveLock);
    const bool yes = live.count(r) != 0;
    ReleaseSRWLockShared(&liveLock);
    return yes;
}
void forget_post(ID3D12Resource* r);
void forget_closed(ID3D12Resource* r);
void forget_live(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&liveLock);
    live.erase(r);
    ReleaseSRWLockExclusive(&liveLock);
    forget_post(r);  // (ours made for it: a veil's, a hand-back's)
}
// A resource the game made (F1b: a view of it may be made again while it lives).
void note_live(void* object) {
    if (!object || ownCalls || !(opts.stages & kStagePost)) return;
    auto* r = static_cast<ID3D12Resource*>(object);
    AcquireSRWLockExclusive(&liveLock);
    live.insert(r);
    ReleaseSRWLockExclusive(&liveLock);
    if (!attach_sentinel(r, kKindLive, 0)) forget_live(r);
}

// Focus screen masks: the descriptors each resolved index names (CPU addresses), watched: a game write over one
// suspends the masks at once (a texture made again at the same index: our table would name the old one) and makes the
// next tables wait for a fresh read of it.
std::atomic<SIZE_T> maskWatch[64] = {};
std::atomic<uint64_t> maskWatchHit{0};  // (the slots whose descriptor was written)
std::atomic<bool> maskWatching{false};
std::atomic<UINT64> maskHeapGpuNow{0};  // the heap the resolved values were looked up in: a draw in another reads none
std::atomic<uint64_t> maskSuspend{0};   // the frame (+1) in which no slot is resolved (a stale slice 1 or table)
// (ace_multiview_mask_writers) the resolved slots' textures, followed for writers other than their producer
struct MaskWriterTexture {
    ID3D12Resource* tex = nullptr;  // (identity only: no reference)
    int slot = -1;
};
constexpr uint32_t kMaskWriterTextures = 8;
SRWLOCK maskWriterLock = SRWLOCK_INIT;
MaskWriterTexture maskWriterSet[kMaskWriterTextures];  // (maskWriterLock)
std::atomic<uint32_t> maskWriterN{0};
bool mask_writers_on() {
    return opts.maskWriters && maskWriterN.load(std::memory_order_relaxed) != 0;
}
void mask_writers_set(const MaskWriterTexture* t, uint32_t n) {
    if (!opts.maskWriters) return;
    AcquireSRWLockExclusive(&maskWriterLock);
    for (uint32_t i = 0; i < n; ++i) maskWriterSet[i] = t[i];
    maskWriterN.store(n, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&maskWriterLock);
}
int mask_writer_slot(ID3D12Resource* r) {  // (-1: not a resolved slot's texture)
    if (!r || !mask_writers_on()) return -1;
    int slot = -1;
    AcquireSRWLockShared(&maskWriterLock);
    for (uint32_t i = 0; i < maskWriterN.load(std::memory_order_relaxed) && slot < 0; ++i)
        if (maskWriterSet[i].tex == r) slot = maskWriterSet[i].slot;
    ReleaseSRWLockShared(&maskWriterLock);
    return slot;
}
void mask_watch(SIZE_T from, SIZE_T to) {
    for (uint32_t i = 0; i < 64; ++i) {
        const SIZE_T w = maskWatch[i].load(std::memory_order_relaxed);
        if (w && w >= from && w < to) {
            maskWatchHit.fetch_or(1ull << i, std::memory_order_relaxed);
            maskSuspend.store(frames.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
    }
}
void census_view(D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* r, uint8_t kind, const void* desc = nullptr,
                 ID3D12Resource* counter = nullptr) {
    if (!recording.load(std::memory_order_relaxed) || ownCalls) return;
    if (maskWatching.load(std::memory_order_relaxed)) mask_watch(h.ptr, h.ptr + 1);
    const int64_t t0 = ticks();
    struct Spent {
        int64_t t0;
        ~Spent() {
            recViews.fetch_add(1, std::memory_order_relaxed);
            recViewTicks.fetch_add(static_cast<uint64_t>(ticks() - t0), std::memory_order_relaxed);
        }
    } spent{t0};
    UINT index = 0;
    const std::shared_ptr<HeapRec> heap = heap_at_cpu(h.ptr, index);
    if (!heap) return;
    ViewRec rec;
    std::memset(&rec, 0, sizeof(rec));  // (the bytes are the record's identity: no stray padding)
    rec.resource = r;
    rec.counter = counter;
    rec.kind = kind;
    rec.hasDesc = desc ? 1 : 0;
    if (desc) {
        if (kind == 1)
            rec.srv = *static_cast<const D3D12_SHADER_RESOURCE_VIEW_DESC*>(desc);
        else if (kind == 2)
            rec.uav = *static_cast<const D3D12_UNORDERED_ACCESS_VIEW_DESC*>(desc);
        else
            rec.cbv = *static_cast<const D3D12_CONSTANT_BUFFER_VIEW_DESC*>(desc);
    }
    if (r) {
        const D3D12_RESOURCE_DESC d = real_desc(r);
        rec.w = static_cast<uint32_t>(std::min<UINT64>(d.Width, UINT32_MAX));
        rec.h = d.Height;
        rec.format = d.Format;
        rec.dim = d.Dimension;
        rec.mips = d.MipLevels;
        rec.samples = d.SampleDesc.Count;
    }
    heap->ids[index].store(intern(rec), std::memory_order_relaxed);
    if (heap->visible) heap->origin[index].store(0, std::memory_order_relaxed);
}
// A descriptor copy of n descriptors from src to dst (CBV/SRV/UAV heaps): the records follow, and a shader-visible
// slot notes the CPU-heap slot its bytes came from.
void census_copy(SIZE_T dst, SIZE_T src, UINT n, UINT step) {
    if (!recording.load(std::memory_order_relaxed)) return;
    if (maskWatching.load(std::memory_order_relaxed)) mask_watch(dst, dst + static_cast<SIZE_T>(n) * step);
    descCopied.fetch_add(n, std::memory_order_relaxed);
    UINT di = 0, si = 0;
    for (UINT done = 0; done < n;) {
        const std::shared_ptr<HeapRec> d = heap_at_cpu(dst + static_cast<SIZE_T>(done) * step, di);
        const std::shared_ptr<HeapRec> s = heap_at_cpu(src + static_cast<SIZE_T>(done) * step, si);
        if (!d) {  // (a heap we don't follow: the rest of this range not either)
            descUntracked.fetch_add(n - done, std::memory_order_relaxed);
            return;
        }
        const UINT run = std::min({n - done, d->count - di, s ? s->count - si : n - done});
        for (UINT i = 0; i < run; ++i) {
            const uint32_t id = s ? s->ids[si + i].load(std::memory_order_relaxed) : 0;
            d->ids[di + i].store(id, std::memory_order_relaxed);
            if (d->visible) {
                SIZE_T from = 0;
                if (s && !s->visible)
                    from = s->cpu + static_cast<SIZE_T>(si + i) * step;
                else if (s)
                    from = s->origin[si + i].load(std::memory_order_relaxed);
                d->origin[di + i].store(from, std::memory_order_relaxed);
            }
        }
        done += run;
    }
}
// What the descriptor at a shader-visible GPU handle names (false: not a heap we follow, or nothing recorded there).
bool census_descriptor(UINT64 gpu, DescRecord& out) {
    UINT index = 0;
    const std::shared_ptr<HeapRec> h = heap_at_gpu(gpu, index);
    return h && rec_of(h->ids[index].load(std::memory_order_relaxed), out);
}

// Each root signature's descriptor tables (RootShape, d3d12_multiview_logic.h), read as the game makes it.
SRWLOCK rootShapeLock = SRWLOCK_INIT;
std::unordered_map<ID3D12RootSignature*, std::shared_ptr<const RootShape>> rootShapes;

void census_root(ID3D12RootSignature* r, const void* blob, SIZE_T size) {
    if (!recording.load(std::memory_order_relaxed) || !r) return;
    ComPtr<ID3D12VersionedRootSignatureDeserializer> de;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&de))) ||
        FAILED(de->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) || !v)
        return;
    auto shape = std::make_shared<RootShape>(root_shape(v->Desc_1_1));
    AcquireSRWLockExclusive(&rootShapeLock);
    rootShapes[r] = std::move(shape);
    ReleaseSRWLockExclusive(&rootShapeLock);
}
std::shared_ptr<const RootShape> shape_of(ID3D12RootSignature* r) {
    AcquireSRWLockShared(&rootShapeLock);
    std::shared_ptr<const RootShape> s;
    if (const auto it = rootShapes.find(r); it != rootShapes.end()) s = it->second;
    ReleaseSRWLockShared(&rootShapeLock);
    return s;
}

// Views of a room texture that name no slice (null desc): one of slice 0, as the game's shaders declare (a Texture2D);
// D3D12's default view of a 2-layer texture would be an array of both. Recorded as made (F1b: our tables remake them).
void STDMETHODCALLTYPE srvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    Room room;
    if (!desc && !ownCalls && room_of(r, &room)) {
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = room.format;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (room.samples > 1) {
            s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            s.Texture2D.MipLevels = room.mips;
        }
        census_view(h, r, 1, &s);
        return srvOriginal(d, r, &s, h);
    }
    census_view(h, r, 1, desc);
    srvOriginal(d, r, desc, h);
}
void STDMETHODCALLTYPE uavHook(ID3D12Device* d, ID3D12Resource* r, ID3D12Resource* counter,
                               const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    Room room;
    if (!desc && !ownCalls && room_of(r, &room)) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = room.format;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        census_view(h, r, 2, &u, counter);
        return uavOriginal(d, r, counter, &u, h);
    }
    census_view(h, r, 2, desc, counter);
    uavOriginal(d, r, counter, desc, h);
}
using CbvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*,
                                       D3D12_CPU_DESCRIPTOR_HANDLE);
CbvFn cbvOriginal;
void STDMETHODCALLTYPE cbvHook(ID3D12Device* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    census_view(h, nullptr, 3, desc);
    cbvOriginal(d, desc, h);
}

// Our view heaps, on the device the game makes its first room view on (a game may make its views before its session).
bool view_heaps(ID3D12Device* d) {
    if (rtvHeap && dsvHeap) return true;
    Own own;
    const D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvSlots},
        dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvSlots};
    if (FAILED(d->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtvHeap))) ||
        FAILED(d->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsvHeap)))) {
        rtvHeap.Reset();
        dsvHeap.Reset();
        if (say(kSayView, 4))
            log_line("d3d12 multiview: our view heaps refused: room views left single (no focus views)");
        return false;
    }
    rtvStep = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    dsvStep = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    return true;
}

// The game's render target / depth view of a room texture: ours of both slices and of slice 1, made beside it, only
// when the resource's real desc says two layers (a resource made some way we don't see at a room's old address is not
// one).
void make_views(ID3D12Device* d, ID3D12Resource* r, const Room& room, bool depth, DXGI_FORMAT format, UINT mip,
                D3D12_CPU_DESCRIPTOR_HANDLE game, D3D12_DSV_FLAGS dsvFlags = D3D12_DSV_FLAG_NONE) {
    if (real_desc(r).DepthOrArraySize != 2) {
        if (say(kSayNotLayered, 4))
            logf(
                "d3d12 multiview: a view of %p: our record says room texture, its desc says one layer: no views of "
                "ours",
                static_cast<void*>(r));
        erase_room(r, 0);
        return;
    }
    AcquireSRWLockExclusive(&viewLock);
    if (!view_heaps(d)) {
        ReleaseSRWLockExclusive(&viewLock);
        return;
    }
    auto& slotOf = depth ? dsvSlotOf : rtvSlotOf;
    uint32_t& used = depth ? dsvUsed : rtvUsed;
    uint32_t slot;
    if (const auto it = slotOf.find(game.ptr); it != slotOf.end()) {
        slot = it->second;
    } else if (used + 2 <= (depth ? kDsvSlots : kRtvSlots)) {
        slot = used;
        used += 2;
        slotOf[game.ptr] = slot;
    } else {
        views.erase(game.ptr);
        ReleaseSRWLockExclusive(&viewLock);
        bump(kViewSlotsFull);
        if (say(kSayView, 4))
            logf(
                "d3d12 multiview: our %s view slots are full (%u): a view left single (%llu so far; the summary counts "
                "them)",
                depth ? "depth" : "render target", depth ? kDsvSlots : kRtvSlots,
                static_cast<unsigned long long>(count(kViewSlotsFull)));
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE both = (depth ? dsvHeap : rtvHeap)->GetCPUDescriptorHandleForHeapStart();
    both.ptr += static_cast<SIZE_T>(slot) * (depth ? dsvStep : rtvStep);
    D3D12_CPU_DESCRIPTOR_HANDLE second = both;
    second.ptr += depth ? dsvStep : rtvStep;
    Own own;
    if (depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC v{};
        v.Format = format;
        v.Flags = dsvFlags;
        if (room.samples > 1) {
            v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
            v.Texture2DMSArray = {0, 2};
            dsvOriginal(d, r, &v, both);
            v.Texture2DMSArray = {1, 1};
        } else {
            v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            v.Texture2DArray = {mip, 0, 2};
            dsvOriginal(d, r, &v, both);
            v.Texture2DArray = {mip, 1, 1};
        }
        dsvOriginal(d, r, &v, second);
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC v{};
        v.Format = format;
        if (room.samples > 1) {
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
            v.Texture2DMSArray = {0, 2};
            rtvOriginal(d, r, &v, both);
            v.Texture2DMSArray = {1, 1};
        } else {
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            v.Texture2DArray = {mip, 0, 2, 0};
            rtvOriginal(d, r, &v, both);
            v.Texture2DArray = {mip, 1, 1, 0};
        }
        rtvOriginal(d, r, &v, second);
    }
    views[game.ptr] = {r, both, second, depth, depth && (dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0};
    ReleaseSRWLockExclusive(&viewLock);
}
// F1b stage 1's final pass: the game's render target views of textures that aren't room textures, 2D, single-sample,
// in a display format (its swap chain images among them): what a full-screen draw into one of them writes.
struct PlainRtv {
    ID3D12Resource* resource = nullptr;  // (identity and the bind's lifetime only: the game binds it alive)
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint64_t w = 0;
    uint32_t h = 0, samples = 0;
};
SRWLOCK plainLock = SRWLOCK_INIT;
std::unordered_map<SIZE_T, PlainRtv> plainRtvs;  // under plainLock, by the view's CPU handle
// (focus_aa's triggers) every RTV / DSV of a texture that isn't a room, by its CPU handle: draws and clears into them
// are writes the deferred redraw's "written later" check sees. Under plainLock.
std::unordered_map<SIZE_T, ID3D12Resource*> aaTargets;
// (focus screen masks) every RTV of a texture that isn't a room (2D, one slice, one sample, mip 0), by its CPU handle: a
// mask its producer draws at its own scale of the atlas (a half-resolution one). Under plainLock.
std::unordered_map<SIZE_T, PlainRtv> maskRtvs;
// (the chain off's display tail) every RTV of a texture that isn't a room (2D, one slice, mip 0), by its CPU handle: an
// atlas-size LDR target after the tonemap a texture of ours stands in for. Under plainLock.
std::unordered_map<SIZE_T, PlainRtv> anyRtvs;
bool any_rtv(D3D12_CPU_DESCRIPTOR_HANDLE h, PlainRtv& out) {
    AcquireSRWLockShared(&plainLock);
    const auto it = anyRtvs.find(h.ptr);
    const bool found = it != anyRtvs.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&plainLock);
    return found;
}
bool mask_rtv(D3D12_CPU_DESCRIPTOR_HANDLE h, PlainRtv& out) {
    AcquireSRWLockShared(&plainLock);
    const auto it = maskRtvs.find(h.ptr);
    const bool found = it != maskRtvs.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&plainLock);
    return found;
}
bool aa_auto();  // (focus_aa's triggers on: below)
ID3D12Resource* aa_target_of(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    AcquireSRWLockShared(&plainLock);
    const auto it = aaTargets.find(h.ptr);
    ID3D12Resource* r = it != aaTargets.end() ? it->second : nullptr;
    ReleaseSRWLockShared(&plainLock);
    return r;
}
// The game's OpenXR swap chain images (swapchain_images) and the projection views submitted last (submitted): the
// image the headset gets, the final pass's target traced back from it.
SRWLOCK chainLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, const void*> chainOf;       // under chainLock (no reference: the chain holds them)
std::unordered_map<const void*, SubmittedLayout> submittedNow;  // under chainLock: last xrEndFrame's, by chain
bool swapchain_image(ID3D12Resource* r) {
    AcquireSRWLockShared(&chainLock);
    const bool found = chainOf.count(r) != 0;
    ReleaseSRWLockShared(&chainLock);
    return found;
}
bool submitted_layout(ID3D12Resource* r, SubmittedLayout& out) {
    AcquireSRWLockShared(&chainLock);
    bool found = false;
    if (const auto it = chainOf.find(r); it != chainOf.end())
        if (const auto sub = submittedNow.find(it->second); sub != submittedNow.end()) out = sub->second, found = true;
    ReleaseSRWLockShared(&chainLock);
    return found;
}
void forget_plain(SIZE_T start, SIZE_T end) {
    AcquireSRWLockExclusive(&plainLock);
    if (end == start + 1) {
        plainRtvs.erase(start);
        aaTargets.erase(start);
        maskRtvs.erase(start);
        anyRtvs.erase(start);
    } else {
        for (auto it = anyRtvs.begin(); it != anyRtvs.end();)
            it = it->first >= start && it->first < end ? anyRtvs.erase(it) : std::next(it);
        for (auto it = plainRtvs.begin(); it != plainRtvs.end();)
            it = it->first >= start && it->first < end ? plainRtvs.erase(it) : std::next(it);
        for (auto it = maskRtvs.begin(); it != maskRtvs.end();)
            it = it->first >= start && it->first < end ? maskRtvs.erase(it) : std::next(it);
        for (auto it = aaTargets.begin(); it != aaTargets.end();)
            it = it->first >= start && it->first < end ? aaTargets.erase(it) : std::next(it);
    }
    ReleaseSRWLockExclusive(&plainLock);
}
bool plain_rtv(D3D12_CPU_DESCRIPTOR_HANDLE h, PlainRtv& out) {
    AcquireSRWLockShared(&plainLock);
    const auto it = plainRtvs.find(h.ptr);
    const bool found = it != plainRtvs.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&plainLock);
    return found;
}
void forget_view(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    AcquireSRWLockExclusive(&viewLock);
    views.erase(h.ptr);
    ReleaseSRWLockExclusive(&viewLock);
    forget_plain(h.ptr, h.ptr + 1);
}
void forget_views(SIZE_T start, SIZE_T end) {  // [start, end): descriptors written over by a copy
    AcquireSRWLockExclusive(&viewLock);
    for (auto it = views.begin(); it != views.end();)
        it = it->first >= start && it->first < end ? views.erase(it) : std::next(it);
    ReleaseSRWLockExclusive(&viewLock);
    forget_plain(start, end);
}
// Our view for a game handle, while its resource is still a room texture.
bool view_of(D3D12_CPU_DESCRIPTOR_HANDLE h, View& out) {
    AcquireSRWLockShared(&viewLock);
    const auto it = views.find(h.ptr);
    const bool found = it != views.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&viewLock);
    return found && room_of(out.resource);
}

void STDMETHODCALLTYPE rtvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    Room room;
    if (ownCalls) return rtvOriginal(d, r, desc, h);
    if (!room_of(r, &room)) {
        forget_view(h);
        rtvOriginal(d, r, desc, h);
        if (r && aa_auto()) {
            AcquireSRWLockExclusive(&plainLock);
            aaTargets[h.ptr] = r;
            ReleaseSRWLockExclusive(&plainLock);
        }
        if (r && opts.screenMasks &&
            (!desc || (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && desc->Texture2D.MipSlice == 0) ||
             (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY && desc->Texture2DArray.MipSlice == 0 &&
              desc->Texture2DArray.FirstArraySlice == 0 && desc->Texture2DArray.ArraySize == 1))) {
            const D3D12_RESOURCE_DESC rd = r->GetDesc();  // (not a room texture: its own desc)
            const DXGI_FORMAT f = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : rd.Format;
            if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.DepthOrArraySize == 1 &&
                rd.SampleDesc.Count == 1) {
                AcquireSRWLockExclusive(&plainLock);
                maskRtvs[h.ptr] = {r, f, rd.Width, rd.Height, rd.SampleDesc.Count};
                ReleaseSRWLockExclusive(&plainLock);
            }
        }
        if (r && (opts.stages & kStagePost) &&
            (!desc || (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && desc->Texture2D.MipSlice == 0) ||
             (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY && desc->Texture2DArray.MipSlice == 0 &&
              desc->Texture2DArray.FirstArraySlice == 0 && desc->Texture2DArray.ArraySize == 1))) {
            const D3D12_RESOURCE_DESC rd = r->GetDesc();  // (not a room texture: its own desc)
            const DXGI_FORMAT f = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : rd.Format;
            if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.DepthOrArraySize == 1 &&
                rd.SampleDesc.Count == 1) {
                AcquireSRWLockExclusive(&plainLock);
                anyRtvs[h.ptr] = {r, f, rd.Width, rd.Height, rd.SampleDesc.Count};
                ReleaseSRWLockExclusive(&plainLock);
            }
        }
        if (r && (opts.stages & kStagePost) &&
            (!desc || (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && desc->Texture2D.MipSlice == 0) ||
             (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY && desc->Texture2DArray.MipSlice == 0 &&
              desc->Texture2DArray.FirstArraySlice == 0 && desc->Texture2DArray.ArraySize == 1)) &&
            swapchain_image(r)) {
            const D3D12_RESOURCE_DESC rd = r->GetDesc();  // (not a room texture: its own desc)
            const DXGI_FORMAT f = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : rd.Format;
            if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rd.DepthOrArraySize == 1) {
                AcquireSRWLockExclusive(&plainLock);
                plainRtvs[h.ptr] = {r, f, rd.Width, rd.Height, rd.SampleDesc.Count};
                ReleaseSRWLockExclusive(&plainLock);
            }
        }
        return;
    }
    if (opts.screenMasks) forget_plain(h.ptr, h.ptr + 1);  // (a plain target's handle now a room's)
    D3D12_RENDER_TARGET_VIEW_DESC v{};
    if (desc) {
        v = *desc;
    } else {
        v.Format = room.format;
        v.ViewDimension = room.samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
    }
    rtvOriginal(d, r, &v, h);
    const bool single =
        v.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D || v.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS;
    if (single)
        make_views(d, r, room, false, v.Format,
                   v.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D ? v.Texture2D.MipSlice : 0, h);
    else
        forget_view(h);
}
void STDMETHODCALLTYPE dsvHook(ID3D12Device* d, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookViews);
    Room room;
    if (ownCalls) return dsvOriginal(d, r, desc, h);
    if (!room_of(r, &room)) {
        forget_view(h);
        dsvOriginal(d, r, desc, h);
        if (r && aa_auto()) {
            AcquireSRWLockExclusive(&plainLock);
            aaTargets[h.ptr] = r;
            ReleaseSRWLockExclusive(&plainLock);
        }
        return;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC v{};
    if (desc) {
        v = *desc;
    } else {
        v.Format = room.format;
        v.ViewDimension = room.samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
    }
    dsvOriginal(d, r, &v, h);
    const bool single =
        v.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D || v.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMS;
    if (single)  // (read-only depth views too, with their flags)
        make_views(d, r, room, true, v.Format,
                   v.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D ? v.Texture2D.MipSlice : 0, h, v.Flags);
    else
        forget_view(h);
}

// A descriptor copy over a game view's handle: the handle now names another view (ours of the old one goes).
void STDMETHODCALLTYPE copyDescriptorsHook(ID3D12Device* d, UINT nDst, const D3D12_CPU_DESCRIPTOR_HANDLE* dst,
                                           const UINT* dstSizes, UINT nSrc, const D3D12_CPU_DESCRIPTOR_HANDLE* src,
                                           const UINT* srcSizes, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    HookClock clock(kHookViews);
    copyDescriptorsOriginal(d, nDst, dst, dstSizes, nSrc, src, srcSizes, type);
    if (recording.load(std::memory_order_relaxed) && !ownCalls && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        dst && src) {
        // Walk both range lists in step (D3D12's rule: the same total, ranges of any sizes).
        const UINT step = d->GetDescriptorHandleIncrementSize(type);
        UINT di = 0, si = 0, dOff = 0, sOff = 0;
        while (di < nDst && si < nSrc) {
            const UINT dLeft = (dstSizes ? dstSizes[di] : 1) - dOff, sLeft = (srcSizes ? srcSizes[si] : 1) - sOff;
            const UINT n = std::min(dLeft, sLeft);
            census_copy(dst[di].ptr + static_cast<SIZE_T>(dOff) * step, src[si].ptr + static_cast<SIZE_T>(sOff) * step,
                        n, step);
            dOff += n;
            sOff += n;
            if (dOff == (dstSizes ? dstSizes[di] : 1)) ++di, dOff = 0;
            if (sOff == (srcSizes ? srcSizes[si] : 1)) ++si, sOff = 0;
        }
    }
    if (ownCalls || (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) || !dst) return;
    const UINT step = d->GetDescriptorHandleIncrementSize(type);
    for (UINT i = 0; i < nDst; ++i)
        forget_views(dst[i].ptr, dst[i].ptr + static_cast<SIZE_T>(dstSizes ? dstSizes[i] : 1) * step);
}
void STDMETHODCALLTYPE copySimpleHook(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                      D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    HookClock clock(kHookViews);
    copySimpleOriginal(d, n, dst, src, type);
    if (recording.load(std::memory_order_relaxed) && !ownCalls && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        census_copy(dst.ptr, src.ptr, n, d->GetDescriptorHandleIncrementSize(type));
    if (ownCalls || (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV)) return;
    forget_views(dst.ptr, dst.ptr + static_cast<SIZE_T>(n) * d->GetDescriptorHandleIncrementSize(type));
}

// ---- root signatures ----

HRESULT root_made(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out, HookClock& clock);
HRESULT STDMETHODCALLTYPE rootHook(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out) {
    HookClock clock(kHookRoots);
    const HRESULT hr = root_made(d, node, blob, size, riid, out, clock);
    if (SUCCEEDED(hr) && out && *out && !ownCalls && riid == __uuidof(ID3D12RootSignature))
        census_root(static_cast<ID3D12RootSignature*>(*out), blob, size);  // (the game's tables: ours is a root CBV)
    return hr;
}
HRESULT root_made(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out,
                  HookClock& clock) {
    if (ownCalls || !hooked.load(std::memory_order_relaxed) || failed.load() || !opts.root) {
        const HRESULT hr = clock.d3d12([&] { return rootOriginal(d, node, blob, size, riid, out); });
        if (!ownCalls && SUCCEEDED(hr) && out &&
            *out) {  // (an address a root signature of ours had: not ours any more)
            AcquireSRWLockExclusive(&rootLock);
            roots.erase(static_cast<ID3D12RootSignature*>(*out));
            rootMasks.erase(static_cast<ID3D12RootSignature*>(*out));
            ReleaseSRWLockExclusive(&rootLock);
        }
        return hr;
    }
    std::vector<uint8_t> appended;
    uint32_t index = 0, maskIndex = UINT32_MAX;
    std::string why;
    HRESULT hr = E_FAIL;
    const bool ok = append_root_params(blob, size, opts.reg, opts.space, opts.screenMasks ? dxil::kMaskSpace : 0,
                                       appended, index, maskIndex, why) &&
                    ensure_constants(d);
    if (ok) hr = clock.d3d12([&] { return rootOriginal(d, node, appended.data(), appended.size(), riid, out); });
    if (ok && FAILED(hr) && maskIndex != UINT32_MAX) {  // (refused with our table: again with our CBV alone)
        uint32_t none = 0;
        if (append_root_params(blob, size, opts.reg, opts.space, 0, appended, index, none, why)) {
            hr = clock.d3d12([&] { return rootOriginal(d, node, appended.data(), appended.size(), riid, out); });
            logf(
                "d3d12 multiview: screen masks: a root signature refused with our mask table (0x%08lx): made with our "
                "constants alone, its twins read the eye masks",
                static_cast<unsigned long>(hr));
        }
        maskIndex = UINT32_MAX;
    }
    if (!ok || FAILED(hr)) {
        bump(kRootsRefused);
        if (say(kSayRootRefused, 16))
            logf("d3d12 multiview: a root signature left as made (%s): its pipelines get no twin",
                 !ok ? (why.empty() ? "no constants buffer" : why.c_str()) : "D3D12 refused it with our parameter");
        hr = clock.d3d12([&] { return rootOriginal(d, node, blob, size, riid, out); });
        if (SUCCEEDED(hr) && out && *out) {
            AcquireSRWLockExclusive(&rootLock);
            roots.erase(static_cast<ID3D12RootSignature*>(*out));
            rootMasks.erase(static_cast<ID3D12RootSignature*>(*out));
            ReleaseSRWLockExclusive(&rootLock);
        }
        return hr;
    }
    if (out && *out) {
        AcquireSRWLockExclusive(&rootLock);
        roots[static_cast<ID3D12RootSignature*>(*out)] = index;
        if (maskIndex != UINT32_MAX)
            rootMasks[static_cast<ID3D12RootSignature*>(*out)] = maskIndex;
        else
            rootMasks.erase(static_cast<ID3D12RootSignature*>(*out));
        ReleaseSRWLockExclusive(&rootLock);
    }
    bump(kRootsAppended);
    if (opts.screenMasks && say(kSayMaskTable, 6))
        logf("d3d12 multiview: screen masks: root signature %p: %s", out ? *out : nullptr,
             maskIndex != UINT32_MAX
                 ? ("our mask table appended as parameter " + std::to_string(maskIndex) + " (t0-t7 space" +
                    std::to_string(dxil::kMaskSpace) + ", pixel stage)")
                       .c_str()
                 : "no mask table (its space taken or its 64-DWORD budget full): its twins read the eye masks");
    if (say(kSayRoot, 4))
        logf("d3d12 multiview: root signature %p: our constants appended as parameter %u (b%u space%u)",
             out ? *out : nullptr, index, opts.reg, opts.space);
    return hr;
}
bool root_mask_index(ID3D12RootSignature* r, uint32_t& index) {
    if (!r) return false;
    AcquireSRWLockShared(&rootLock);
    const auto it = rootMasks.find(r);
    const bool found = it != rootMasks.end();
    if (found) index = it->second;
    ReleaseSRWLockShared(&rootLock);
    return found;
}
bool root_index(ID3D12RootSignature* r, uint32_t& index) {
    if (!r) return false;
    AcquireSRWLockShared(&rootLock);
    const auto it = roots.find(r);
    const bool found = it != roots.end();
    if (found) index = it->second;
    ReleaseSRWLockShared(&rootLock);
    return found;
}

// ---- twins: made on our worker ----

struct Job {
    ID3D12PipelineState* game = nullptr;  // (identity only)
    std::shared_ptr<Twin> twin;
    StreamCopy stream;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12Device2> device;
    std::vector<uint8_t> vs, ps;  // the game's containers (copied)
    bool perEye = false;          // a per-eye pipeline's twin (F1b stage 2)
    bool masks = false;           // focus screen masks: its root signature has our mask table (the rules run)
};
// F1b stage 2: a pipeline whose vertex shader isn't a stereo one, its twin job kept until the game first draws it into
// one eye of the room targets (most never are: shadows, UI). The job's copies count against kPerEyeMostBytes.
struct PerEye {
    Job job;
    std::shared_ptr<Twin> twin;
    bool queued = false;
    size_t bytes = 0;
    int writesUav = -1;  // its VS or PS declares a UAV (PSV0): 1, 0, or -1 not known
};
SRWLOCK perEyeLock = SRWLOCK_INIT;
std::unordered_map<ID3D12PipelineState*, std::unique_ptr<PerEye>> perEyes;
std::atomic<size_t> perEyeBytes{0};
constexpr size_t kPerEyeMostBytes = 256u << 20;
void erase_per_eye(ID3D12PipelineState* pso, uint64_t generation /* 0: any */) {
    std::shared_ptr<Twin> gone;
    AcquireSRWLockExclusive(&perEyeLock);
    if (const auto it = perEyes.find(pso);
        it != perEyes.end() && (!generation || (it->second->twin && it->second->twin->generation == generation))) {
        gone = it->second->twin;
        perEyeBytes.fetch_sub(it->second->bytes);
        perEyes.erase(it);
    }
    ReleaseSRWLockExclusive(&perEyeLock);
    if (gone)
        if (ID3D12PipelineState* t = gone->pso.exchange(nullptr)) {
            t->Release();
            bump(kTwinsDropped);
        }
}
std::mutex jobMutex;
std::condition_variable jobWake;
std::deque<Job> jobs;
std::atomic<bool> workerOn{false};
uint32_t jobsInFlight = 0;                                   // under jobMutex
std::atomic<uint64_t> poolBusy{0}, poolBusyAtFirstFrame{0};  // our twin threads' working time (QPC ticks)
std::atomic<ULONGLONG> lastTwinTick{0};
std::atomic<uint64_t> queuedHits{0}, queuedMisses{0};  // twins queued with their shaders in the disk cache, or not
std::atomic<uint64_t> stepRatesDoubled{0};             // stereo twins whose layout's per-instance step rates doubled

size_t queue_length() {
    std::lock_guard<std::mutex> lock(jobMutex);
    return jobs.size();
}

std::wstring cache_dir() {
    return opts.cacheDir.empty() ? log_directory() + L"\\dxil-cache" : opts.cacheDir;
}

// Whether a twin's two shaders are in the disk cache already (twin_shaders reads them there: no rewrite).
bool twin_cached(const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps, bool perEye = false,
                 bool masks = false) {
    if (vs.empty()) return false;
    const D3D12_SHADER_BYTECODE v{vs.data(), vs.size()}, p{ps.data(), ps.size()};
    const std::wstring stem =
        cache_dir() + L"\\" +
        std::filesystem::path(twin_cache_key(v, p, opts.space, opts.reg, kTwinRewriteVersion, perEye, masks)).wstring();
    return GetFileAttributesW((stem + L".vs.dxil").c_str()) != INVALID_FILE_ATTRIBUTES &&
           GetFileAttributesW((stem + L".ps.dxil").c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::shared_ptr<const dxil::ProjectionPair> projection_of(const std::vector<uint8_t>& vs);  // (focus_aa)
bool aa_auto();
void aa_count(const char* why);    // (focus_aa's per-second tally of why a focus view wasn't done: every exit counts)
uint64_t aaDeferredTicksNow();     // (the deferred list's time so far, below)
uint64_t aaBookTicksNow();         // (... of it, the book and checks)

void aa_drop_jobs(const void* list);    // (focus_aa's work of a list reset before it was submitted)
void aa_drop_finals(const void* list);  // (... and its final pass's capture)
std::atomic<uint64_t> recordGenNext{0};
void aa_forget_jobs(const void* resource);  // (... and of a room texture let go)
bool book_state(ID3D12Resource* r, uint32_t sub, D3D12_RESOURCE_STATES& out, const char*& why);
void aa_fire(List* l, bool draw);  // (focus_aa's armed triggers, below)
void aa_close(List* l);
void aa_sites_log();
// focus_aa: a stereo pipeline whose pixel shader writes motion vectors as k * (current NDC - previous NDC) of two
// clip positions (dxil::velocity_encoding), the current one known from its vertex shader's projection pair: how its
// values become pixels towards the previous frame (the scale per eye pixel; sign by which one is the minuend).
struct Velocity {
    bool found = false;
    float perNdc[2] = {};  // the stored value times perNdc[c] x eye size is eye pixels towards the previous frame
    std::string why;
};
SRWLOCK velocityLock = SRWLOCK_INIT;
std::unordered_map<const void*, Velocity> velocityOf;  // the game's pipeline -> its vectors' encoding
std::mutex velocityCacheLock;
std::unordered_map<uint64_t, dxil::VelocityEncoding> velocityCache;  // by the pixel shader's hash
void note_velocity(const void* pso, const std::vector<uint8_t>& ps, const dxil::ProjectionPair* pair) {
    if (ps.empty()) return;
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : ps) h = (h ^ b) * 1099511628211ull;
    dxil::VelocityEncoding e;
    {
        std::lock_guard<std::mutex> lock(velocityCacheLock);
        if (const auto it = velocityCache.find(h); it != velocityCache.end()) e = it->second;
    }
    if (!e.found && e.why.empty()) {
        int inRows = 0, outRows = 0;
        // (only a pixel shader with one output row: a vectors target; any other isn't disassembled)
        if (!dxil::signature_free_rows(ps.data(), ps.size(), inRows, outRows) || outRows != 1) {
            e.why = "not a one-target pixel shader";
        } else {
            e = dxil::velocity_encoding(dxil::disassemble(ps.data(), ps.size()));
        }
        std::lock_guard<std::mutex> lock(velocityCacheLock);
        velocityCache[h] = e;
    }
    if (!e.found) return;
    Velocity v;
    // NDC x is 2 per eye width, y 2 per eye height up; pixels y down: a stored k * (cur - prev) is (cur - prev) px x
    // (k * 2 / size): towards the previous frame is its negation in x, and in y twice negated.
    const bool current = pair && pair->found && e.minuend == pair->otherName;
    const bool previous = pair && pair->found && e.subtrahend == pair->otherName;
    if (!current && !previous) {
        v.why = "which of its two positions is the current one isn't known (no projection pair names one)";
    } else {
        const float sign = current ? 1.0f : -1.0f;
        v.found = true;
        v.perNdc[0] = -sign / (2.0f * e.k);
        v.perNdc[1] = sign / (2.0f * e.k);
    }
    if (say(kSayFocusAaVelocity, 8))
        logf("d3d12 multiview: focus aa: pipeline %p writes motion vectors as %.3g x (%s - %s) of NDC: %s", pso, e.k,
             e.minuend.c_str(), e.subtrahend.c_str(),
             v.found ? (std::string("eye pixels towards the previous frame = value x (") + std::to_string(v.perNdc[0]) +
                        " x eye width, " + std::to_string(v.perNdc[1]) + " x eye height)")
                           .c_str()
                     : v.why.c_str());
    AcquireSRWLockExclusive(&velocityLock);
    velocityOf[pso] = v;
    ReleaseSRWLockExclusive(&velocityLock);
}
bool velocity_of(const void* pso, Velocity& out) {
    AcquireSRWLockShared(&velocityLock);
    const auto it = velocityOf.find(pso);
    const bool found = it != velocityOf.end();
    if (found) out = it->second;
    ReleaseSRWLockShared(&velocityLock);
    return found && out.found;
}
void masks_register(const Job& job, const MaskInfo& m);  // (focus screen masks: below)
// ---- texture detail per view (Options::peripheryMip): the stereo twins' pixel shaders add row 6.y's mip levels to the
// eyes' implicit-LOD samples (6.z the focus views', 0) ----
std::atomic<bool> mipTwins{false};  // the twins made and the lists recorded from now on carry it
std::atomic<float> mipEyes{0.0f};   // the eyes' bias, written into each frame's constants
std::atomic<uint64_t> mipTwinsMade{0}, mipSamples{0}, mipWithout{0}, mipEyeDraws{0};
void note_bias(const TwinShaders& t, const void* game, const char* which) {
    if (t.biased) {
        mipTwinsMade.fetch_add(1, std::memory_order_relaxed);
        mipSamples.fetch_add(static_cast<uint64_t>(t.biasedSamples), std::memory_order_relaxed);
        static std::atomic<int> biasSaid{0};
        if (biasSaid.fetch_add(1) < 2)
            logf(
                "d3d12 multiview: periphery texture detail: pipeline %p's %s twin's pixel shader carries the per-view "
                "mip bias (%d sample(s) biased%s)",
                game, which, t.biasedSamples, t.fromCache ? ", from the disk cache" : "");
        return;
    }
    mipWithout.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> withoutSaid{0};
    if (withoutSaid.fetch_add(1) < 16)
        logf(
            "d3d12 multiview: periphery texture detail: pipeline %p's %s twin made WITHOUT the mip bias (%s): its eyes "
            "draw at the game's texture detail",
            game, which, t.biasWhy.c_str());
}

// Focus culling's split: a stereo pipeline's focus-flag twin (its focus views where row 6.x is 1, the game's instances
// and layout as they are), made from the job's stream before the doubled twin rewrites its shaders and step rates.
std::atomic<uint64_t> flagTwinsMade{0}, flagTwinsRefused{0};
void make_flag_twin(Job& job) {
    const D3D12_SHADER_BYTECODE vs{job.vs.data(), job.vs.size()}, ps{job.ps.data(), job.ps.size()};
    const bool bias = mipTwins.load(std::memory_order_relaxed);
    const TwinShaders f = twin_shaders(vs, ps, opts.space, opts.reg, cache_dir(), false, job.masks, true, bias);
    if (bias && f.why.empty()) note_bias(f, job.game, "focus-flag");
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = E_FAIL;
    if (f.why.empty()) {
        set_stream_shader(job.stream, job.stream.vsAt, f.vs);
        set_stream_shader(job.stream, job.stream.psAt, f.ps.empty() ? job.ps : f.ps);
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{job.stream.bytes.size(), job.stream.bytes.data()};
        Own own;
        hr = streamPsoOriginal(job.device.Get(), &desc, IID_PPV_ARGS(&pso));
        // (the stream back on the job's own copies of the game's shaders: f's go with this call)
        set_stream_shader(job.stream, job.stream.vsAt, job.vs);
        set_stream_shader(job.stream, job.stream.psAt, job.ps);
    }
    if (!pso) {
        job.twin->flagRefused.store(true);
        flagTwinsRefused.fetch_add(1);
        static std::atomic<int> refusedSaid{0};
        if (refusedSaid.fetch_add(1) < 24)
            logf("d3d12 multiview: pipeline %p: no focus-flag twin (%s): split lists leave its draws to the eyes",
                 static_cast<void*>(job.game), f.why.empty() ? "D3D12 refused its pipeline" : f.why.c_str());
        return;
    }
    bool published = false;
    AcquireSRWLockExclusive(&twinLock);
    if (const auto it = twins.find(job.game); it != twins.end() && it->second == job.twin) {
        job.twin->flagPso.store(pso, std::memory_order_release);
        published = true;
    }
    ReleaseSRWLockExclusive(&twinLock);
    if (!published) {
        pso->Release();
        return;
    }
    static std::atomic<int> madeSaid{0};
    if (flagTwinsMade.fetch_add(1) < 1 || madeSaid.fetch_add(1) < 8)
        logf("d3d12 multiview: pipeline %p: focus-flag twin %p ready (%s)", static_cast<void*>(job.game),
             static_cast<void*>(pso), f.fromCache ? "from the disk cache" : "rewritten");
}
void make_twin_now(Job& job) {
    if (!job.perEye && focusCullMode.load(std::memory_order_relaxed)) make_flag_twin(job);
    const D3D12_SHADER_BYTECODE vs{job.vs.data(), job.vs.size()}, ps{job.ps.data(), job.ps.size()};
    // (per-eye twins draw the focus views only: the eyes stay the game's pipeline, unbiased)
    const bool bias = !job.perEye && mipTwins.load(std::memory_order_relaxed);
    const TwinShaders s = twin_shaders(vs, ps, opts.space, opts.reg, cache_dir(), job.perEye, job.masks, false, bias);
    if (bias && s.why.empty()) note_bias(s, job.game, "doubled");
    if (!s.why.empty()) {
        if (!job.perEye) set_kind(job.game, kPipeTwinRefused);
        job.twin->why = s.why;
        job.twin->refused.store(true);
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no %s: %s", static_cast<void*>(job.game),
                 job.perEye ? "per-eye twin" : "twin", s.why.c_str());
        return;
    }
    // A stereo twin is drawn with doubled instances: its per-instance elements step at twice the rate.
    uint32_t stepsDoubled = 0;
    std::string stepWhy;
    if (!job.perEye && !double_instance_steps(job.stream, stepsDoubled, stepWhy)) {
        set_kind(job.game, kPipeTwinRefused);
        job.twin->why = stepWhy;
        job.twin->refused.store(true);
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: %s (its draws stay as the game made them, eyes only)",
                 static_cast<void*>(job.game), stepWhy.c_str());
        return;
    }
    if (stepsDoubled) stepRatesDoubled.fetch_add(1, std::memory_order_relaxed);
    if (aa_auto() && !job.perEye) {  // (the twin is in the map already: written under its lock, read under it)
        std::shared_ptr<const dxil::ProjectionPair> pair = projection_of(job.vs);
        note_velocity(job.game, job.ps, pair.get());
        AcquireSRWLockExclusive(&twinLock);
        job.twin->proj = std::move(pair);
        ReleaseSRWLockExclusive(&twinLock);
    }
    if (job.masks && !s.producerWhy.empty() && say(kSayMaskProducerTwin, 32))
        logf("d3d12 multiview: screen masks: pipeline %p's per-eye twin: a mask producer kept eye only (%s)",
             static_cast<void*>(job.game), s.producerWhy.c_str());
    if (job.masks && (!s.maskReads.empty() || s.producer)) {  // (set before the twin is published, as `proj`)
        auto m = std::make_shared<MaskInfo>();
        m->reads = s.maskReads;
        m->producer = s.producer;
        m->mapped = s.producerMapped;
        m->unmapped = s.producerUnmapped;
        if (s.producer) {  // (whether it can be drawn at another scale than the atlas's: see mask_plain_producer)
            const std::string ir = dxil::disassemble(job.ps.data(), job.ps.size());
            m->readsPos = ir.empty() ? -1 : dxil::producer_shape(ir).readsPosition ? 1 : 0;
        }
        masks_register(job, *m);
        job.twin->masks = std::move(m);
    }
    set_stream_shader(job.stream, job.stream.vsAt, s.vs);
    set_stream_shader(job.stream, job.stream.psAt, s.ps.empty() ? job.ps : s.ps);  // (the game's desc memory is gone)
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{job.stream.bytes.size(), job.stream.bytes.data()};
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr;
    {
        Own own;
        hr = streamPsoOriginal(job.device.Get(), &desc, IID_PPV_ARGS(&pso));
    }
    if (FAILED(hr) || !pso) {
        if (!job.perEye) set_kind(job.game, kPipeTwinRefused);
        char why[64];
        std::snprintf(why, sizeof(why), "D3D12 refused its pipeline (0x%08lx)", static_cast<unsigned long>(hr));
        job.twin->why = why;
        job.twin->refused.store(true);
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: its twin refused by D3D12 (0x%08lx)", static_cast<void*>(job.game),
                 static_cast<unsigned long>(hr));
        return;
    }
    // Published only if the game's pipeline is still the one this job was for (not released, not made again at its
    // address): else ours goes at once.
    bool published = false;
    if (job.perEye) {
        AcquireSRWLockExclusive(&perEyeLock);
        if (const auto it = perEyes.find(job.game); it != perEyes.end() && it->second->twin == job.twin) {
            job.twin->pso.store(pso, std::memory_order_release);
            published = true;
        }
        ReleaseSRWLockExclusive(&perEyeLock);
    } else {
        AcquireSRWLockExclusive(&twinLock);
        if (const auto it = twins.find(job.game); it != twins.end() && it->second == job.twin) {
            job.twin->pso.store(pso, std::memory_order_release);
            published = true;
        }
        ReleaseSRWLockExclusive(&twinLock);
    }
    if (!published) {
        pso->Release();
        bump(kTwinsDropped);
        return;
    }
    bump(job.perEye ? kPerEyeTwins : kTwinsMade);
    if (s.fromCache && !job.perEye) bump(kTwinsFromCache);
    if (say(job.perEye ? kSayPerEyeTwin : kSayTwin, 24))
        logf("d3d12 multiview: pipeline %p: %s %p ready (%s; pixel shader %s; %u per-instance step rate(s) doubled)",
             static_cast<void*>(job.game), job.perEye ? "per-eye twin" : "twin", static_cast<void*>(pso),
             s.fromCache ? "from the disk cache" : "rewritten", s.ps.empty() ? "the game's" : "rewritten",
             stepsDoubled);
}
// A twin made (or refused): a stereo one is no longer pending, and a game thread waiting for it (twin_now) goes on.
std::mutex twinReadyLock;
std::condition_variable twinReady;
void make_twin(Job& job) {
    make_twin_now(job);
    if (job.perEye) return;
    stereoPending.fetch_sub(1);
    std::lock_guard<std::mutex> lock(twinReadyLock);
    twinReady.notify_all();
}

// Twins are made from the game's pipeline creations on (opts.twinsEarly), beside its own load, on a few threads below
// normal priority: a twin made from the disk cache is one driver compile, and a game's stereo draws get no focus pass
// until their twin lands (F1a run 4: twins only from the first frame, one thread: the focus views filled in over 20 s).
// twinsEarly off: from the first frame on, one thread (run 1: the rewrites beside the game's load cost 29 s).
void worker_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(jobMutex);
            jobWake.wait(lock, [] { return !jobs.empty() && (opts.twinsEarly || frames.load() > 0); });
            job = std::move(jobs.front());
            jobs.pop_front();
            ++jobsInFlight;
        }
        const int64_t t0 = ticks();
        make_twin(job);
        poolBusy.fetch_add(static_cast<uint64_t>(ticks() - t0));
        lastTwinTick.store(GetTickCount64());
        bool drained;
        {
            std::lock_guard<std::mutex> lock(jobMutex);
            --jobsInFlight;
            drained = jobs.empty() && jobsInFlight == 0;  // (the last of our threads to finish says it, once)
        }
        if (drained && say(kSayDrained, 8)) {
            const ULONGLONG now = GetTickCount64(), s0 = sessionTick.load(), f0 = firstFrameTick.load();
            logf(
                "d3d12 multiview: twins: the queue is empty, the last twin landed %.1f s after the session (%s%.1f s "
                "%s the first frame); %llu made (%llu from the disk cache, %llu rewritten), %llu refused in all; "
                "queued "
                "%llu with their shaders cached, %llu not; our %u thread(s) busy %.1f s in all (%.1f s before the "
                "first "
                "frame)",
                s0 ? (now - s0) / 1000.0 : -1.0, f0 ? "" : "no first frame yet: ", f0 ? (now - f0) / 1000.0 : 0.0,
                f0 ? "after" : "before", static_cast<unsigned long long>(count(kTwinsMade)),
                static_cast<unsigned long long>(count(kTwinsFromCache)),
                static_cast<unsigned long long>(count(kTwinsMade) - count(kTwinsFromCache)),
                static_cast<unsigned long long>(count(kTwinsRefused)),
                static_cast<unsigned long long>(queuedHits.load()),
                static_cast<unsigned long long>(queuedMisses.load()), opts.twinsEarly ? opts.twinThreads : 1u,
                ms(poolBusy.load()) / 1000.0, ms(f0 ? poolBusyAtFirstFrame.load() : poolBusy.load()) / 1000.0);
        }
    }
}

std::vector<uint8_t> copy_shader(const D3D12_SHADER_BYTECODE& b) {
    if (!b.pShaderBytecode || !b.BytecodeLength) return {};
    const auto* p = static_cast<const uint8_t*>(b.pShaderBytecode);
    return std::vector<uint8_t>(p, p + b.BytecodeLength);
}

void queue_job(Job&& job);

// F1b stage 2: a pipeline that isn't a stereo one kept as a per-eye twin job (the stream and shaders copied now), queued
// when the game first draws it into one eye of the room targets (per_eye_twin). Within kPerEyeMostBytes, else not kept.
void keep_per_eye(ID3D12Device* device, ID3D12PipelineState* pso, Job&& job) {
    if (job.stream.rootAt == SIZE_MAX) return;
    ID3D12RootSignature* root = nullptr;
    std::memcpy(&root, job.stream.bytes.data() + job.stream.rootAt, sizeof(root));
    uint32_t index;
    if (!root_index(root, index) || FAILED(device->QueryInterface(IID_PPV_ARGS(&job.device)))) return;
    const D3D12_SHADER_BYTECODE vs = stream_shader(job.stream, job.stream.vsAt);
    auto keep = std::make_unique<PerEye>();
    keep->bytes =
        job.stream.bytes.size() + vs.BytecodeLength + stream_shader(job.stream, job.stream.psAt).BytecodeLength;
    for (const auto& b : job.stream.store) keep->bytes += b.size();
    if (perEyeBytes.fetch_add(keep->bytes) + keep->bytes > kPerEyeMostBytes) {
        perEyeBytes.fetch_sub(keep->bytes);
        if (say(kSayPerEye, 1))
            logf("d3d12 multiview: per eye: the pipelines kept for per-eye twins reached %zu MB: later ones get none",
                 kPerEyeMostBytes >> 20);
        return;
    }
    const D3D12_SHADER_BYTECODE ps = stream_shader(job.stream, job.stream.psAt);
    const int vsUav = psv_declares_uav(vs.pShaderBytecode, vs.BytecodeLength);
    const int psUav = ps.pShaderBytecode ? psv_declares_uav(ps.pShaderBytecode, ps.BytecodeLength) : 0;
    keep->writesUav = vsUav == 1 || psUav == 1 ? 1 : vsUav == 0 && psUav == 0 ? 0 : -1;
    keep->twin = std::make_shared<Twin>();
    keep->twin->generation = twinGeneration.fetch_add(1) + 1;
    if (!attach_sentinel(pso, kKindPerEye, keep->twin->generation)) {
        perEyeBytes.fetch_sub(keep->bytes);
        return;
    }
    job.root = root;
    job.vs = copy_shader(vs);
    job.ps = copy_shader(stream_shader(job.stream, job.stream.psAt));
    job.game = pso;
    job.twin = keep->twin;
    job.perEye = true;
    uint32_t maskAt = 0;
    job.masks = opts.screenMasks && root_mask_index(root, maskAt);
    keep->job = std::move(job);
    AcquireSRWLockExclusive(&perEyeLock);
    perEyes[pso] = std::move(keep);
    ReleaseSRWLockExclusive(&perEyeLock);
}

// A per-eye pipeline's twin at a draw: 2 ready (in `twin`), 1 queued or refused (`refused`), 0 none kept. The first
// sight queues its job.
int per_eye_twin(ID3D12PipelineState* pso, ID3D12PipelineState*& twin, bool& refused, int& writesUav) {
    twin = nullptr;
    refused = false;
    writesUav = -1;
    AcquireSRWLockShared(&perEyeLock);
    const auto it = perEyes.find(pso);
    PerEye* p = it != perEyes.end() ? it->second.get() : nullptr;
    if (p) {
        twin = p->twin->pso.load(std::memory_order_acquire);
        refused = p->twin->refused.load(std::memory_order_relaxed);
        writesUav = p->writesUav;
    }
    const bool queue = p && !p->queued && p->writesUav != 1;  // (a UAV writer's twin is never made)
    ReleaseSRWLockShared(&perEyeLock);
    if (!p) return 0;
    if (twin) return 2;
    if (queue) {
        Job job;
        bool take = false;
        AcquireSRWLockExclusive(&perEyeLock);
        if (const auto at = perEyes.find(pso); at != perEyes.end() && !at->second->queued) {
            at->second->queued = true;
            job = std::move(at->second->job);
            perEyeBytes.fetch_sub(at->second->bytes);
            at->second->bytes = 0;
            take = true;
        }
        ReleaseSRWLockExclusive(&perEyeLock);
        if (take) queue_job(std::move(job));
    }
    return 1;
}

// One line per (pipeline, eye, decision), the first 128: what a per-eye draw got.
SRWLOCK perEyeSayLock = SRWLOCK_INIT;
std::unordered_set<uint64_t> perEyeSaid;
void per_eye_said(ID3D12PipelineState* pso, int eye, const char* what) {
    const uint64_t key = (reinterpret_cast<uint64_t>(pso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(what)) + eye;
    AcquireSRWLockExclusive(&perEyeSayLock);
    const bool first = perEyeSaid.size() < 128 && perEyeSaid.insert(key).second;
    ReleaseSRWLockExclusive(&perEyeSayLock);
    if (!first) return;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(pso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    logf("d3d12 multiview: per eye: pipeline %p %016llx %016llx into the %s eye: %s", static_cast<void*>(pso),
         static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second), eye ? "right" : "left",
         what);
}

// A pipeline the game made or loaded: what its address held goes; if its vertex shader is a stereo one, a twin job (the
// stream copied now: the game's desc is only valid during its call) and a sentinel that drops the twin with it.
void note_pipeline(ID3D12Device* device, void* object, const void* stream, size_t size) {
    if (!object || ownCalls) return;
    auto* pso = static_cast<ID3D12PipelineState*>(object);
    erase_twin(pso, 0);
    erase_per_eye(pso, 0);
    Job job;
    // ([experiment] shader_dump: the game's shaders as this path sees them, every pipeline whatever becomes of it)
    const bool dump = shader_dump_on();
    const bool copied = dump && copy_stream(stream, size, job.stream);
    if (copied) {
        const D3D12_SHADER_BYTECODE vs = stream_shader(job.stream, job.stream.vsAt),
                                    ps = stream_shader(job.stream, job.stream.psAt);
        shader_dump_pso(object, shader_dump_note("vs", vs.pShaderBytecode, vs.BytecodeLength),
                        shader_dump_note("ps", ps.pShaderBytecode, ps.BytecodeLength), nullptr);
    }
    if (!hooked.load(std::memory_order_relaxed) || failed.load()) return;
    if (!opts.root) {  // (the bisect: no root signature appended, so no twin)
        set_kind(pso, kPipeRootRefused);
        return;
    }
    if (!copied && (dump || !copy_stream(stream, size, job.stream))) {  // (an unknown subobject, or not VS/PS: no twin)
        set_kind(pso, kPipeNotCopied);
        return;
    }
    const D3D12_SHADER_BYTECODE vs = stream_shader(job.stream, job.stream.vsAt);
    // (the censuses and F1b's lines name pipelines by their shaders: ACE's are unnamed)
    if (opts.census || opts.stages) {
        auto fnv = [](const D3D12_SHADER_BYTECODE& b) {
            uint64_t h = 14695981039346656037ull;
            const auto* p = static_cast<const uint8_t*>(b.pShaderBytecode);
            for (size_t i = 0; p && i < b.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
            return h;
        };
        const std::pair<uint64_t, uint64_t> h{fnv(vs), fnv(stream_shader(job.stream, job.stream.psAt))};
        AcquireSRWLockExclusive(&vsHashLock);
        vsHashes[pso] = h;
        ReleaseSRWLockExclusive(&vsHashLock);
    }
    if (!is_stereo_vs(vs)) {
        set_kind(pso, kPipeNotStereo);
        if (opts.stages & kStagePerEye) keep_per_eye(device, pso, std::move(job));
        return;
    }
    set_kind(pso, kPipeRootRefused);  // (until the twin is queued below)
    if (job.stream.rootAt == SIZE_MAX) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: no root signature in its desc", object);
        return;
    }
    ID3D12RootSignature* root = nullptr;
    std::memcpy(&root, job.stream.bytes.data() + job.stream.rootAt, sizeof(root));
    uint32_t index;
    if (!root_index(root, index)) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: its root signature %p has no parameter of ours", object,
                 static_cast<void*>(root));
        return;
    }
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&job.device)))) return;
    auto twin = std::make_shared<Twin>();
    twin->generation = twinGeneration.fetch_add(1) + 1;
    if (!attach_sentinel(pso, kKindPipeline, twin->generation)) {
        bump(kTwinsRefused);
        if (say(kSayTwinRefused, 48))
            logf("d3d12 multiview: pipeline %p: no twin: its lifetime can't be followed", object);
        return;
    }
    job.root = root;
    job.vs = copy_shader(vs);
    job.ps = copy_shader(stream_shader(job.stream, job.stream.psAt));
    job.game = pso;
    job.twin = twin;
    uint32_t maskAt = 0;
    job.masks = opts.screenMasks && root_mask_index(root, maskAt);
    AcquireSRWLockExclusive(&twinLock);
    twins[pso] = twin;
    ReleaseSRWLockExclusive(&twinLock);
    set_kind(pso, kPipeTwin);
    stereoPending.fetch_add(1);
    queue_job(std::move(job));
}

// A twin job on our threads (started with the first): shaders already in the disk cache first (no rewrite, one driver
// compile each).
void queue_job(Job&& job) {
    const bool cached = twin_cached(job.vs, job.ps, job.perEye, job.masks);
    (cached ? queuedHits : queuedMisses).fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(jobMutex);
        if (cached)
            jobs.push_front(std::move(job));
        else
            jobs.push_back(std::move(job));
        if (!workerOn.exchange(true)) {
            const uint32_t n = opts.twinsEarly ? std::clamp<uint32_t>(opts.twinThreads, 1, 8) : 1;
            for (uint32_t i = 0; i < n; ++i) std::thread(worker_loop).detach();
            logf("d3d12 multiview: twins: %u thread(s) of ours below normal priority, %s", n,
                 opts.twinsEarly ? "from the game's pipeline creations on (disk-cache hits first)"
                                 : "from the game's first frame on (twinsAfterFirstFrame)");
        }
    }
    jobWake.notify_one();
}

// A load from the game's pipeline library: found, or not (the game then compiles the pipeline and, as most do, stores
// it). Our root signature parameter changes every desc, so the first launch with it misses (the first misses logged).
void library_load(HRESULT hr, LPCWSTR name) {
    if (ownCalls) return;
    if (SUCCEEDED(hr)) {
        bump(kLibraryHits);
        return;
    }
    bump(kLibraryMisses);
    if (say(kSayLibrary, 4))
        logf(
            "d3d12 multiview: the game's pipeline library didn't have '%ls' (0x%08lx): the game compiles it (with our "
            "root "
            "signature parameter its stored pipelines no longer match, until it stores them again)",
            name ? name : L"?", static_cast<unsigned long>(hr));
}

// A pipeline the game made with its own cached blob (a PSO cache it keeps between launches): taken, or refused (made
// for another desc: with our root signature parameter every blob of a launch without it; the game then compiles).
void cached_blob(size_t bytes, HRESULT hr) {
    if (!bytes) return;
    bump(kCachedGiven);
    if (SUCCEEDED(hr)) return;
    bump(kCachedRefused);
    if (say(kSayCached, 4))
        logf("d3d12 multiview: a pipeline's cached blob (%zu B) refused by D3D12 (0x%08lx): the game compiles it again",
             bytes, static_cast<unsigned long>(hr));
}

// A compute pipeline's thread group size (its CS's PSV0), for cutting its dispatches to the focus views (F1b).
SRWLOCK threadsLock = SRWLOCK_INIT;
std::unordered_map<ID3D12PipelineState*, std::array<uint32_t, 3>> computeThreads;
// focus_aa's camera motion: a game's motion-vector packing pass (dxil::camera_motion_encoding), found by structure in
// each compute pipeline's shader on a worker thread (cached by the shader's hash), and the root CBV each of its
// dispatches this frame read its constant buffer from (one per eye).
struct PackingPass {
    dxil::CameraMotionEncoding enc;
};
SRWLOCK packingLock = SRWLOCK_INIT;
std::unordered_map<const void*, std::shared_ptr<const PackingPass>> packingOf;  // pso -> its encoding (found ones)
std::atomic<uint32_t> packingChecked{0}, packingFound{0};
struct PackingWork {
    const void* pso;
    std::shared_ptr<const std::vector<uint8_t>> cs;
    bool aa = true, cull = false;  // (the same worker: focus_aa's packing pass, focus culling's shapes)
    bool masks = false;            // (focus screen masks: a compute producer recognised, logged)
    uint64_t cullSeq = 0;          // (focus culling: its pending reflection, read here unless a dispatch read it first)
};
void cull_check(const void* pso, uint64_t hash, const std::function<const std::string&()>& ir);  // (focus culling)
bool cull_claim(const void* pso, uint64_t seq);
uint64_t cull_pend(const void* pso, const std::shared_ptr<const std::vector<uint8_t>>& cs);
bool cull_deferred();
std::mutex packingQueueLock;
std::condition_variable packingWake;
std::deque<PackingWork> packingQueue;
bool packingWorker = false;
std::unordered_map<uint64_t, std::shared_ptr<const PackingPass>> packingCache;  // by hash (null: not one)
// Focus screen masks: a compute pass that makes a screen-space mask from depth (an ambient-occlusion pass,
// dxil::compute_producer_shape) has no twin for the focus views: its mask stays the eye's. One line per shader says it
// was recognised and how (the rows its UV is made with tell a per-eye dispatch's offset from a whole-atlas one).
// The producers found, by pipeline (the diagnostics at their dispatches, ao_dispatch): the shape the line names.
struct AoPipe {
    uint64_t hash = 0;
    dxil::ComputeProducerShape shape;
    uint32_t threads[3] = {};
};
SRWLOCK aoPipeLock = SRWLOCK_INIT;
std::unordered_map<const void*, std::shared_ptr<const AoPipe>> aoPipes;  // under aoPipeLock
std::atomic<uint32_t> aoPipesN{0};
void ao_pipe_set(const void* pso, std::shared_ptr<const AoPipe> p) {
    AcquireSRWLockExclusive(&aoPipeLock);
    if (p)
        aoPipes[pso] = std::move(p);
    else
        aoPipes.erase(pso);
    aoPipesN.store(static_cast<uint32_t>(aoPipes.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&aoPipeLock);
}
std::shared_ptr<const AoPipe> ao_pipe(const void* pso) {
    if (!aoPipesN.load(std::memory_order_relaxed)) return nullptr;
    AcquireSRWLockShared(&aoPipeLock);
    std::shared_ptr<const AoPipe> p;
    if (const auto it = aoPipes.find(pso); it != aoPipes.end()) p = it->second;
    ReleaseSRWLockShared(&aoPipeLock);
    return p;
}
std::unordered_map<uint64_t, std::shared_ptr<const AoPipe>> maskComputeSeen;  // by the shader's hash (null: not one)
void mask_compute_check(const void* pso, uint64_t hash, const std::vector<uint8_t>& code,
                        const std::function<const std::string&()>& ir) {
    {
        std::unique_lock<std::mutex> lock(packingQueueLock);
        if (const auto it = maskComputeSeen.find(hash); it != maskComputeSeen.end()) {
            std::shared_ptr<const AoPipe> p = it->second;  // (another pipeline of the same shader: named the same)
            lock.unlock();
            if (p) ao_pipe_set(pso, std::move(p));
            return;
        }
    }
    const std::string& text = ir();
    const dxil::ComputeProducerShape c = text.find("textureStore") != std::string::npos
                                             ? dxil::compute_producer_shape(text)
                                             : dxil::ComputeProducerShape{};
    std::shared_ptr<const AoPipe> pipe;
    if (c.found) {
        auto made = std::make_shared<AoPipe>();
        made->hash = hash;
        made->shape = c;
        psv_numthreads(code.data(), code.size(), made->threads);
        pipe = std::move(made);
    }
    {
        std::lock_guard<std::mutex> lock(packingQueueLock);
        maskComputeSeen[hash] = pipe;
    }
    if (pipe) ao_pipe_set(pso, pipe);
    if (!c.found || !say(kSayMaskCompute, 16)) return;
    std::string rows;
    for (const int r : c.uvRows) rows += (rows.empty() ? "" : ", ") + std::to_string(r);
    uint32_t n[3] = {};
    const bool threads = psv_numthreads(code.data(), code.size(), n);
    logf(
        "d3d12 multiview: screen masks: compute pipeline %p (cs %016llx, %ux%ux%u threads) makes a screen-space mask "
        "from depth (a sample at its thread's UV, cb space%u b%u registers %s; the position rebuilt by the block at "
        "register %d; stored at u%u space%u): no compute producer is made again for the focus views, its mask stays "
        "the eye's",
        pso, static_cast<unsigned long long>(hash), threads ? n[0] : 0, threads ? n[1] : 0, threads ? n[2] : 0,
        c.cbSpace, c.cbReg, rows.c_str(), c.block, c.uavReg, c.uavSpace);
}
void packing_check(const PackingWork& w) {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : *w.cs) h = (h ^ b) * 1099511628211ull;
    std::string disassembly;
    bool disassembled = false;
    const auto ir_of = [&]() -> const std::string& {
        if (!disassembled) disassembly = dxil::disassemble(w.cs->data(), w.cs->size()), disassembled = true;
        return disassembly;
    };
    if (w.cull && cull_claim(w.pso, w.cullSeq)) cull_check(w.pso, h, ir_of);
    if (w.masks) mask_compute_check(w.pso, h, *w.cs, ir_of);
    if (!w.aa) return;
    std::shared_ptr<const PackingPass> found;
    bool cached = false;
    {
        std::lock_guard<std::mutex> lock(packingQueueLock);
        if (const auto it = packingCache.find(h); it != packingCache.end()) found = it->second, cached = true;
    }
    if (!cached) {
        const std::string& ir = ir_of();
        if (ir.find("textureStore") != std::string::npos) {
            auto e = dxil::camera_motion_encoding(ir);
            if (e.found) {
                auto pp = std::make_shared<PackingPass>();
                pp->enc = e;
                found = pp;
            }
        }
        std::lock_guard<std::mutex> lock(packingQueueLock);
        packingCache[h] = found;
    }
    if (found) {
        AcquireSRWLockExclusive(&packingLock);
        packingOf[w.pso] = found;
        ReleaseSRWLockExclusive(&packingLock);
        if (packingFound.fetch_add(1) < 4)
            logf(
                "d3d12 multiview: focus aa: pipeline %p makes camera motion from depth (cb space %u register %u; "
                "rows %d-%d inverse, %d-%d current, %d-%d previous; factor %.3g,%.3g; y %s; pixel offset row %d)",
                w.pso, found->enc.cbSpace, found->enc.cbReg, found->enc.inverse, found->enc.inverse + 3,
                found->enc.current, found->enc.current + 3, found->enc.previous, found->enc.previous + 3,
                found->enc.factor[0], found->enc.factor[1], found->enc.yNegated ? "negated" : "as is",
                found->enc.pixelOffsetRow);
    }
    packingChecked.fetch_add(1);
}
void cull_forget(const void* pso);  // (focus culling)
void packing_queue(const void* pso, const D3D12_SHADER_BYTECODE& cs, bool aa, bool cull, bool masks = false) {
    if (!cs.pShaderBytecode || !cs.BytecodeLength) return;
    {
        AcquireSRWLockExclusive(&packingLock);  // (a pipeline made again at an old address: not the old one)
        packingOf.erase(pso);
        ReleaseSRWLockExclusive(&packingLock);
    }
    cull_forget(pso);
    const auto* b = static_cast<const uint8_t*>(cs.pShaderBytecode);
    auto bytes = std::make_shared<const std::vector<uint8_t>>(b, b + cs.BytecodeLength);
    // (focus culling: pending until the worker reads it, or a dispatch of it reads it first; the tests may leave it to
    // the dispatch)
    const uint64_t seq = cull ? cull_pend(pso, bytes) : 0;
    const bool deferred = cull && cull_deferred();
    if (deferred && !aa && !masks) return;
    std::lock_guard<std::mutex> lock(packingQueueLock);
    packingQueue.push_back({pso, std::move(bytes), aa, cull && !deferred, masks, seq});
    if (!packingWorker) {
        packingWorker = true;
        std::thread([] {
            for (;;) {
                PackingWork w;
                {
                    std::unique_lock<std::mutex> lock(packingQueueLock);
                    packingWake.wait(lock, [] { return !packingQueue.empty(); });
                    w = std::move(packingQueue.front());
                    packingQueue.pop_front();
                }
                try {
                    packing_check(w);
                } catch (...) {
                }
            }
        }).detach();
    }
    packingWake.notify_one();
}
std::shared_ptr<const PackingPass> packing_of(const void* pso) {
    AcquireSRWLockShared(&packingLock);
    const auto it = packingOf.find(pso);
    std::shared_ptr<const PackingPass> p = it != packingOf.end() ? it->second : nullptr;
    ReleaseSRWLockShared(&packingLock);
    return p;
}
// This frame's dispatches of the packing pass: their constant buffers (root CBV addresses).
struct PackingCapture {
    std::mutex lock;
    uint64_t frame = 0;
    const void* pso = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS va[2] = {};
    uint32_t n = 0;
} packingCapture;
bool aa_auto();
void note_compute(void* object, const D3D12_SHADER_BYTECODE& cs) {
    if (object && !ownCalls && shader_dump_on()) shader_dump_note("cs", cs.pShaderBytecode, cs.BytecodeLength);
    // (focus culling: every compute pipeline's reflection read on the worker while it is on, ace_multiview_focus_cull=1)
    const bool cullOn = focusCullMode.load(std::memory_order_relaxed) == 1;
    // (focus screen masks: a compute mask producer recognised and logged, nothing more; a pipeline made again at an old
    // address isn't the old one until the worker says so)
    if (object && !ownCalls && opts.screenMasks) ao_pipe_set(object, nullptr);
    if (object && !ownCalls && (aa_auto() || cullOn || opts.screenMasks))
        packing_queue(object, cs, aa_auto(), cullOn, opts.screenMasks);
    if (!object || ownCalls || !(opts.stages & kStagePost)) return;
    auto* pso = static_cast<ID3D12PipelineState*>(object);
    {  // (the logs name a compute pipeline by its CS, however it was made: a stream's or a library's too)
        uint64_t h = 14695981039346656037ull;
        const auto* p = static_cast<const uint8_t*>(cs.pShaderBytecode);
        for (size_t i = 0; p && i < cs.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
        AcquireSRWLockExclusive(&vsHashLock);
        vsHashes[pso] = {h, 0};
        ReleaseSRWLockExclusive(&vsHashLock);
    }
    uint32_t n[3] = {};
    const bool known = psv_numthreads(cs.pShaderBytecode, cs.BytecodeLength, n);
    AcquireSRWLockExclusive(&threadsLock);
    if (known)
        computeThreads[pso] = {n[0], n[1], n[2]};
    else
        computeThreads.erase(pso);
    ReleaseSRWLockExclusive(&threadsLock);
}
bool threads_of(ID3D12PipelineState* pso, uint32_t (&n)[3]) {
    AcquireSRWLockShared(&threadsLock);
    const auto it = computeThreads.find(pso);
    const bool found = it != computeThreads.end();
    if (found) std::memcpy(n, it->second.data(), sizeof(n));
    ReleaseSRWLockShared(&threadsLock);
    return found;
}

HRESULT STDMETHODCALLTYPE gfxPsoHook(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid,
                                     void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return gfxPsoOriginal(d, desc, riid, out); });
    if (SUCCEEDED(hr) && !ownCalls) bump(kPipelinesMade);
    if (desc && !ownCalls) cached_blob(desc->CachedPSO.CachedBlobSizeInBytes, hr);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState)) {
        const std::vector<uint8_t> s = stream_of_desc(*desc);
        note_pipeline(d, *out, s.data(), s.size());
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE computePsoHook(ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid,
                                         void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return computePsoOriginal(d, desc, riid, out); });
    // (the logs name it by its CS)
    if (SUCCEEDED(hr) && out && *out && desc && (opts.census || opts.stages) && !ownCalls) {
        uint64_t h = 14695981039346656037ull;
        const auto* p = static_cast<const uint8_t*>(desc->CS.pShaderBytecode);
        for (size_t i = 0; p && i < desc->CS.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
        AcquireSRWLockExclusive(&vsHashLock);
        vsHashes[static_cast<ID3D12PipelineState*>(*out)] = {h, 0};
        ReleaseSRWLockExclusive(&vsHashLock);
    }
    if (SUCCEEDED(hr) && out && *out && !ownCalls) erase_twin(static_cast<ID3D12PipelineState*>(*out), 0);
    if (SUCCEEDED(hr) && out && *out && desc) note_compute(*out, desc->CS);
    return hr;
}
HRESULT STDMETHODCALLTYPE streamPsoHook(ID3D12Device2* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid,
                                        void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return streamPsoOriginal(d, desc, riid, out); });
    if (SUCCEEDED(hr) && !ownCalls) bump(kPipelinesMade);
    if (desc && !ownCalls) {
        StreamCopy look;
        copy_stream(desc->pPipelineStateSubobjectStream, desc->SizeInBytes, look);
        cached_blob(look.cachedBytes, hr);
        if (SUCCEEDED(hr) && out && *out && look.csAt != SIZE_MAX) note_compute(*out, stream_shader(look, look.csAt));
    }
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState))
        note_pipeline(d, *out, desc->pPipelineStateSubobjectStream,
                      desc->SizeInBytes);  // (compute streams: only the erase)
    return hr;
}
HRESULT STDMETHODCALLTYPE libGfxHook(ID3D12PipelineLibrary* lib, LPCWSTR name,
                                     const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return libGfxOriginal(lib, name, desc, riid, out); });
    library_load(hr, name);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState)) {
        ComPtr<ID3D12Device> d;
        if (SUCCEEDED(lib->GetDevice(IID_PPV_ARGS(&d)))) {
            const std::vector<uint8_t> s = stream_of_desc(*desc);
            note_pipeline(d.Get(), *out, s.data(), s.size());
        }
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE libComputeHook(ID3D12PipelineLibrary* lib, LPCWSTR name,
                                         const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return libComputeOriginal(lib, name, desc, riid, out); });
    if (SUCCEEDED(hr) && out && *out && !ownCalls) erase_twin(static_cast<ID3D12PipelineState*>(*out), 0);
    if (SUCCEEDED(hr) && out && *out && desc) note_compute(*out, desc->CS);
    return hr;
}
HRESULT STDMETHODCALLTYPE libStreamHook(ID3D12PipelineLibrary1* lib, LPCWSTR name,
                                        const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out) {
    HookClock clock(kHookPipelines);
    const HRESULT hr = clock.d3d12([&] { return libStreamOriginal(lib, name, desc, riid, out); });
    library_load(hr, name);
    if (SUCCEEDED(hr) && desc && out && *out && riid == __uuidof(ID3D12PipelineState)) {
        ComPtr<ID3D12Device> d;
        if (SUCCEEDED(lib->GetDevice(IID_PPV_ARGS(&d))))
            note_pipeline(d.Get(), *out, desc->pPipelineStateSubobjectStream, desc->SizeInBytes);
    }
    return hr;
}

// 0: not a stereo game pipeline (or not known); 1: stereo, no twin yet; 2: its twin ready (in `twin`).
int twin_of(ID3D12PipelineState* pso, ID3D12PipelineState*& twin) {
    twin = nullptr;
    if (!pso) return 0;
    AcquireSRWLockShared(&twinLock);
    const auto it = twins.find(pso);
    int state = 0;
    if (it != twins.end() && it->second) {
        twin = it->second->pso.load(std::memory_order_acquire);
        state = twin ? 2 : 1;
    }
    ReleaseSRWLockShared(&twinLock);
    return state;
}
// A stereo pipeline's twin refused: why (empty when it has none, or it isn't refused).
std::string refused_why(ID3D12PipelineState* pso) {
    std::string why;
    AcquireSRWLockShared(&twinLock);
    if (const auto it = twins.find(pso); it != twins.end() && it->second && it->second->refused.load())
        why = it->second->why;
    ReleaseSRWLockShared(&twinLock);
    return why;
}

// In a doubling list, a stereo pipeline whose twin is still pending (made since the mode was decided): its twin made
// now on this thread if its job is still queued, else waited for (3 s at most), so the list's eyes all come from
// twins. Null: refused, or not in time (the caller draws it as the game made it and counts the eyes as mixed).
ID3D12PipelineState* twin_now(ID3D12PipelineState* pso) {
    const int64_t t0 = ticks();
    Job job;
    bool took = false;
    {
        std::lock_guard<std::mutex> lock(jobMutex);
        for (auto it = jobs.begin(); it != jobs.end(); ++it)
            if (!it->perEye && it->game == pso) {
                job = std::move(*it);
                jobs.erase(it);
                ++jobsInFlight;
                took = true;
                break;
            }
    }
    if (took) {
        make_twin(job);
        std::lock_guard<std::mutex> lock(jobMutex);
        --jobsInFlight;
    }
    ID3D12PipelineState* twin = nullptr;
    {
        std::unique_lock<std::mutex> lock(twinReadyLock);
        twinReady.wait_for(lock, std::chrono::seconds(3),
                           [&] { return twin_of(pso, twin) != 1 || !refused_why(pso).empty(); });
    }
    const int64_t spent = ticks() - t0;
    twinWaits.fetch_add(1);
    twinWaitTicks.fetch_add(static_cast<uint64_t>(spent));
    if (say(kSayTwinWait, 16))
        logf(
            "d3d12 multiview: doubling: waited %.1f ms on the game's thread for pipeline %p's twin (%s, %s): a "
            "doubling list draws every stereo draw by its twin",
            ms(static_cast<uint64_t>(spent)), static_cast<void*>(pso), took ? "made here" : "made by our thread",
            twin ? "ready" : "not ready: drawn as the game made it");
    return twin;
}

// ---- command lists ----

struct Probe;  // (F1b's slice probe, below)
struct CullSetup;  // (focus culling, below)
struct ListState {
    ID3D12PipelineState* gamePso = nullptr;  // what the game bound
    uint32_t rootIndex = UINT32_MAX;         // our CBV's parameter in the bound root signature (bound), or none
    bool stereo = false;                     // the last viewports were a stereo pass's (made four)
    bool roomTargets = false;                // its targets are bound through views of both slices
    D3D12_VIEWPORT eyes[2] = {};
    D3D12_RECT eyeRects[2] = {};
    bool eyeRectsSet = false;
    ID3D12Resource* debugTarget = nullptr;  // the pass's first render target, a room texture (the debug compose's)
    D3D12_RESOURCE_STATES debugState = D3D12_RESOURCE_STATE_RENDER_TARGET;  // its slice 1's state now (bound: RT)
    uint32_t passFocusDraws = 0;                                            // focus passes drawn in the pass so far
    uint32_t focusSlot = 0;  // the constants' ring slot the pass's focus draws read (its geometry: slotGeometry)
    // The room census (opts.census): the last viewports and the room targets bound.
    uint32_t vpCount = 0;
    D3D12_VIEWPORT vp0{};
    DXGI_FORMAT roomFormat = DXGI_FORMAT_UNKNOWN;
    uint8_t roomRts = 0;
    bool roomDepth = false;
    // The table census (opts.census): the bound root signatures and their descriptor tables.
    ID3D12RootSignature* gfxRoot = nullptr;
    ID3D12RootSignature* computeRoot = nullptr;
    UINT64 gfxTables[64] = {}, computeTables[64] = {};
    uint8_t otherRts = 0;  // render targets bound that aren't room textures
    // F1b stage 1 (post): what a focus pass changes and then puts back. The game's own viewports and scissors (a
    // stereo pass's two, as it set them); the room targets as bound (both-slice views) and their slice-1 views.
    UINT vpN = 0, scN = 0;
    D3D12_VIEWPORT vps[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    D3D12_RECT scs[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT rtN = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE rtBoth[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {},
                                rtSecond[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {}, dsBoth{}, dsSecond{};
    bool dsBound = false, dsRoom = false;
    ID3D12Resource* dsRoomResource = nullptr;  // (focus_aa's role copies) the bound depth room, and its view read-only
    bool dsReadOnly = false;
    ID3D12Resource* rtFirst = nullptr;  // the most colour-like room target bound (the pass's output)
    ID3D12Resource* plainTargets[9] = {};  // (focus_aa's triggers) bound targets that aren't rooms
    uint32_t plainTargetsN = 0;
    // The final pass's target: the one render target bound, not a room texture, in a display format, no depth (its
    // view as the game bound it, put back after our draw into our own texture).
    D3D12_CPU_DESCRIPTOR_HANDLE finalRtv{};
    PlainRtv finalTarget{};
    // Root UAVs set (bits by parameter: a buffer the pass writes), and the compute root arguments as the game set them
    // (put back after our own dispatch: the veil resample). Kinds: 0 none or a table (computeTables), 2 constants,
    // 3 CBV, 4 SRV, 5 UAV.
    uint64_t gfxUavSet = 0, computeUavSet = 0;
    // focus_aa's deferred redraw (the final pass drawn again in a list of ours after the game's submission): the rest
    // of the graphics state it was drawn with, followed only while focus_aa's triggers run (their hooks only then).
    UINT64 gfxSrv[64] = {}, gfxUav[64] = {};
    uint64_t gfxConstSet[64] = {};
    std::unique_ptr<uint32_t[]> gfxConsts;  // 64 x 64 (made at the first constants)
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_VERTEX_BUFFER_VIEW vbs[16] = {};
    uint32_t vbMask = 0;
    D3D12_INDEX_BUFFER_VIEW ib{};
    bool hasIb = false;
    float blend[4] = {1, 1, 1, 1};  // (D3D12's defaults until set)
    UINT stencilRef = 0;
    bool predicated = false;  // SetPredication with a buffer
    UINT viewMask = 0;
    bool viewMaskSet = false;
    D3D12_SHADING_RATE shadingRate = D3D12_SHADING_RATE_1X1;
    D3D12_SHADING_RATE_COMBINER combiners[2] = {D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
                                                D3D12_SHADING_RATE_COMBINER_PASSTHROUGH};
    bool shadingRateSet = false, shadingRateImage = false;
    struct DrawArgs {
        bool indexed = false;
        UINT count = 0, instances = 0, start = 0, startInstance = 0;
        INT baseVertex = 0;
    } lastDraw;
    std::vector<ID3D12Resource*> roomWrites;  // room textures this list wrote, in order (note_write)
    struct RoomWriteInfo {                    // ... each one's writer (a pipeline, or null), why, slices, repeats
        const void* writer = nullptr;
        const char* why = nullptr;
        bool both = false;
        uint32_t n = 1;
    };
    std::vector<RoomWriteInfo> roomWriteInfo;
    bool roomWritesFull = false;              // ... more than it holds: its focus work refused
    bool allWritesFull = false;               // allWrites past what it holds: later writes not all seen
    std::vector<ID3D12Resource*> allWrites;  // textures it wrote by copies, resolves and draws (the final pass's reads)
    uint64_t recordGen = 0;                  // this recording (new_list): a capture of an older one is stale
    // focus_aa: the game's root CBVs (by parameter) and descriptor heaps as bound (put back after our dispatches), and
    // the upscaler inputs this list copied out of room textures for each eye (colour, depth, vectors).
    UINT64 gfxCbv[64] = {};
    ID3D12DescriptorHeap* heaps[2] = {};
    UINT heapN = 0;
    std::vector<AaCopy> aaCopies;  // copies out of room textures since the last upscaler output came back
    // focus_aa's triggers in this list (aa_fire): an eye armed after the game's upscaler call (the mod's observer) or
    // once its inputs' copies are complete (the first draw after them), run once per eye and list.
    struct AaArm {
        bool on = false;
        int site = 0;  // AaSite
        ID3D12Resource* in[3] = {};
        ID3D12Resource* out = nullptr;  // the game's upscaler output (null: not known)
        float told[2] = {};             // the jitter the mod told (eye render px), when `hasTold`
        bool hasTold = false;
        ID3D12Resource* exposure = nullptr;  // the game's exposure texture (the mod's), if any
    } aaArm[2];
    bool aaRan[2] = {};
    uint64_t projFrame = 0;        // the frame (+1) this list's stereo draws were recorded in (focus_aa's jitter)
    bool renderPass = false;       // between BeginRenderPass and EndRenderPass (no dispatch or copy of ours there)
    uint8_t computeKind[64] = {};
    UINT64 computeVa[64] = {};
    // Focus screen masks' diagnostics: the list's dispatches so far, and the ones still to name after a compute mask
    // producer's dispatch (the blur after it isn't recognised).
    uint32_t dispatchN = 0;
    uint32_t aoFollow = 0;
    const void* aoAfter = nullptr;
    uint64_t constSet[64] = {};
    std::unique_ptr<uint32_t[]> consts;  // 64 x 64 (made at the first constants)
    // Each resource's state as this list's barriers left it ((resource, subresource), UINT_MAX: all of it).
    std::map<std::pair<ID3D12Resource*, UINT>, D3D12_RESOURCE_STATES> states;
    // F1b stage 3: the last analysed pass's non-room reads and room output (a pending hand-back's trigger).
    ID3D12Resource* handReads[4] = {};
    ID3D12Resource* handOut = nullptr;
    D3D12_RESOURCE_STATES handState = D3D12_RESOURCE_STATE_COMMON;
    bool handNew = false;
    // F1b: heap-tail slots this recording took (stamped with our fence when the list is submitted, given back when it
    // is reset unsubmitted), and our slice probes recorded in it (finding their results once it has run).
    struct RingUse {
        std::shared_ptr<HeapRec> heap;
        uint32_t at = 0, n = 0;
    };
    std::vector<RingUse> ringUses;
    std::vector<std::shared_ptr<Probe>> probes;
    bool submitted = false;
    // Slice 1's freshness: the room textures bound as targets (through views of both slices, or as the game bound them
    // in a pass that mixes in other targets: slice 0 only), and the draws into them not yet noted (flush_writes).
    ID3D12Resource* targetRooms[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1] = {};
    uint32_t targetRoomsN = 0;
    bool targetsSingle = false;  // bound as the game bound them (a mixed pass): its draws write slice 0 only
    bool pendingWrites = false;
    const char* postWhy = nullptr;  // why stage 1 last kept a pass single (its draw's write noted as slice 0's only)
    bool writesKnown = false;       // the last analysed pass's writes all enumerated (its tables read whole)
    ID3D12Resource* postFrom = nullptr;  // ... a multisampled room it read (its output: that room resolved)
    // Instance doubling: our argument ring's state in this list (COMMON at its start and, put back, at its close), and
    // the states the game's barriers left buffers in that it moved into or out of INDIRECT_ARGUMENT.
    D3D12_RESOURCE_STATES argRingState = D3D12_RESOURCE_STATE_COMMON;
    std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> argStates;
    // The open run of batched ExecuteIndirects (arg_batch): the buffers its dispatch reads, its table (mapped), the
    // entries and commands so far. Closed by ei_cut (a write to them may follow) and at the list's close.
    struct EiBatch {
        bool open = false;
        ID3D12Resource *args = nullptr, *count = nullptr;
        uint8_t* table = nullptr;
        uint32_t entries = 0;
        uint64_t threads = 0;
    } eiBatch;
    // All or none: the mode this list latched at its reset; the twin our last doubled draw left bound (the game's
    // pipeline bound again before any draw that isn't doubled) and the ring slot of the focus constants bound.
    bool doubling = false;
    ID3D12PipelineState* boundTwin = nullptr;
    uint32_t cbvSlot = UINT32_MAX;
    bool cbvMasksOff = false;  // (focus screen masks: the focus constants bound are the flag-0 ones, no slot resolved)
    // (focus screen masks) the last focus_pass's mask_bind: 2 our table read (or no masks), 1 a table bound but none of
    // ours to read, 0 none bound (maskOff says why: MaskOff)
    int maskBound = 2;
    uint8_t maskOff = 0;
    ID3D12Resource* maskWriteRt = nullptr;  // (ace_multiview_mask_writers) a resolved mask's texture bound as a target
    // Focus screen masks: our table's parameter in the bound root signature (UINT32_MAX: none), and the table set there.
    uint32_t maskIndex = UINT32_MAX;
    UINT64 maskTable = 0;
    // ... per list, so a doubled draw costs no lookup: the heap set's table base (maskHeapGpu 0: not looked up yet;
    // maskHeapAt UINT32_MAX: no table there), the game pipeline whose twin's mask reads are cached, the frame (+1) a
    // copy of the indices was last tried in.
    UINT64 maskHeapGpu = 0;
    uint32_t maskHeapAt = UINT32_MAX, maskHeapStep = 0;
    ID3D12PipelineState* maskFor = nullptr;
    std::shared_ptr<const MaskInfo> maskInfo;
    uint64_t maskCopyFrame = 0;
    // ... the (slot, buffer) pairs it took or tried (a draw reading only those costs nothing more: one register in
    // another buffer, as another pipeline reads it, is copied again), and the bound root signature's shape
    struct MaskKnown {
        int slot;
        D3D12_GPU_VIRTUAL_ADDRESS va;
    } maskKnown[32];
    uint32_t maskKnownN = 0;
    ID3D12RootSignature* maskShapeRoot = nullptr;
    std::shared_ptr<const RootShape> maskShape;
    // ... the one render target bound when it isn't a room (a mask drawn at its own scale of the atlas), its view, and
    // whether a depth target was bound with it.
    PlainRtv maskRt{};
    D3D12_CPU_DESCRIPTOR_HANDLE maskRtv{};
    bool maskRtDepth = false;
    // (the chain off) the one render target bound when it isn't a room and no depth is (a display tail's candidate), its
    // view.
    PlainRtv plainRt{};
    D3D12_CPU_DESCRIPTOR_HANDLE plainRtv{};
    // The GPU profile (mv12_gpu_profile): the list's own timestamp pair and statistics query, and the A/B phase it
    // latched at its reset (prof::Phase).
    uint64_t profList = 0, profStats = 0;
    uint8_t profPhase = 0;
    // Focus culling: the states this list's barriers left the game's culling buffers in (ours mirror them), by its
    // buffer index; -1: not moved in this list.
    std::vector<std::pair<ID3D12Resource*, int32_t>> cullStates;
    // Focus culling's split (latched at the reset: a doubling list while focus culling is on): every stereo draw drawn
    // by the game's pipeline for the eyes, then by its focus-flag twin for the focus views; the last draw's flag twin.
    bool split = false;
    ID3D12PipelineState* splitTwin = nullptr;
    // (texture detail per view, latched with split) the eyes drawn by the focus-flag twin too, its flag-0 constants
    bool splitEyesTwin = false;
    std::shared_ptr<CullSetup> cullSetup;  // (stage 3) the setup whose counts' template this list copied last
    // (stage 3) what this list did to a setup's commands, in its order, checked at its submission: our finalize into
    // them, whole or not; a write by another pipeline (ours then differ); a focus draw from ours.
    struct CullEvent {
        std::shared_ptr<CullSetup> setup;
        uint8_t slot = 0;
        uint8_t kind = 0;  // CullEventKind
        // (not whole: why, the skipped dispatch's own why, the pipeline that wrote them; the frame it was recorded in)
        const char* what = nullptr;
        const char* detail = nullptr;
        const void* by = nullptr;
        uint64_t frame = 0;
        uint32_t geom = UINT32_MAX;  // the frame slot of the focus geometry it culled with / drew with
    };
    std::vector<CullEvent> cullEvents;
    // (ace_multiview_focus_cull_trace) the traced frame's events on followed buffers, in this list's order, logged at
    // its submission; the setups' commands whose first focus draw in this list is in it
    std::vector<std::string> cullTrace;
    std::vector<std::pair<const void*, uint8_t>> cullTraceEi;
};
enum CullEventKind : uint8_t { kEvWhole, kEvNotWhole, kEvUse };
SRWLOCK listLock = SRWLOCK_INIT;
std::unordered_map<List*, std::unique_ptr<ListState>> lists;
thread_local List* lastList = nullptr;
thread_local ListState* lastState = nullptr;

// `list` wrote room `r`: focus_aa's deferred work refuses an input written after its trigger. Only while focus_aa's
// triggers run. Past 4096 writes the list is marked (its work refused, never a partial record) and that logged once.
void note_any_write(ListState& s, ID3D12Resource* r) {  // (focus_aa: a texture this list wrote, as far as seen)
    if (!r || ownCalls || !aa_auto()) return;
    if (!s.allWrites.empty() && s.allWrites.back() == r) return;
    if (s.allWrites.size() >= 4096) {
        if (!s.allWritesFull) {
            aa_count("a list wrote textures over 4096 times (its later writes can't be checked)");
            if (say(kSayFocusAaAllWritesFull, 2))
                log_line(
                    "d3d12 multiview: focus aa: a list wrote textures over 4096 times: a final pass in it or "
                    "before it in a submission isn't drawn again by our deferred list");
        }
        s.allWritesFull = true;
        return;
    }
    s.allWrites.push_back(r);
}
void note_plain_targets(ListState& s) {  // (a draw into the bound targets that aren't rooms)
    for (uint32_t i = 0; i < s.plainTargetsN; ++i) note_any_write(s, s.plainTargets[i]);
}
void note_room_write_in_list(ListState* list, ID3D12Resource* r, bool both, const void* writer, const char* why) {
    if (list) note_any_write(*list, r);
    if (!list || ownCalls || !aa_auto()) return;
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
ListState& state_of(List* l) {
    if (l == lastList && lastState) return *lastState;
    const size_t way = (reinterpret_cast<uintptr_t>(l) >> 6) & 7;  // (lists recorded in turn on one thread)
    if (recentList[way] == l && recentState[way]) {
        lastList = l;
        lastState = recentState[way];
        return *lastState;
    }
    AcquireSRWLockShared(&listLock);
    auto it = lists.find(l);
    ListState* s = it != lists.end() ? it->second.get() : nullptr;
    ReleaseSRWLockShared(&listLock);
    if (!s) {
        AcquireSRWLockExclusive(&listLock);
        auto& slot = lists[l];
        if (!slot) slot = std::make_unique<ListState>();
        s = slot.get();
        ReleaseSRWLockExclusive(&listLock);
    }
    lastList = l;
    lastState = s;
    recentList[way] = l;
    recentState[way] = s;
    return *s;
}
// The draws into the bound room targets since the last flush: written on both slices (the focus views drawn with
// them), or on slice 0 alone in a pass bound as the game bound it. Flushed before a barrier, a rebind, a close and a
// post pass's reads, so a reader sees them in order.
// The room each format's stereo draws (the scene, both slices drawn) last wrote, and in which frame: a stale slice 1
// with no fresh lineage is filled from this frame's one of its format (fill_slice1's last resort).
struct StereoWrite {
    ID3D12Resource* room = nullptr;
    uint64_t frame = 0;
};
SRWLOCK stereoLock = SRWLOCK_INIT;
std::unordered_map<int, StereoWrite> stereoWrites;  // under stereoLock, by format
void note_stereo_write(ID3D12Resource* r) {
    Room room{};
    if (!room_of(r, &room)) return;
    AcquireSRWLockExclusive(&stereoLock);
    stereoWrites[static_cast<int>(room.format)] = {r, frames.load(std::memory_order_relaxed)};
    ReleaseSRWLockExclusive(&stereoLock);
}
void forget_stereo_write(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&stereoLock);
    for (auto it = stereoWrites.begin(); it != stereoWrites.end();)
        it = it->second.room == r ? stereoWrites.erase(it) : std::next(it);
    ReleaseSRWLockExclusive(&stereoLock);
}
void flush_writes(ListState& s) {
    if (!s.pendingWrites) return;
    s.pendingWrites = false;
    if (s.stereo && !s.targetsSingle)
        for (uint32_t i = 0; i < s.targetRoomsN; ++i) note_stereo_write(s.targetRooms[i]);
    for (uint32_t i = 0; i < s.targetRoomsN; ++i)
        note_write(
            &s, s.targetRooms[i], !s.targetsSingle, s.gamePso,
            s.targetsSingle ? "a pass that binds room and other targets (left as bound: slice 0 only)" : nullptr);
}
// A draw into the bound targets: its write noted (a post draw kept single: slice 0 only, now).
void note_draw(ListState& s, bool keptSingle) {
    if (!s.targetRoomsN) return;
    if (!keptSingle) {
        s.pendingWrites = true;
        return;
    }
    flush_writes(s);
    for (uint32_t i = 0; i < s.targetRoomsN; ++i)
        note_write(&s, s.targetRooms[i], false, s.gamePso, s.postWhy, s.postFrom);
}
void drop_probe(const std::shared_ptr<Probe>& p);
// A list reset (or made): slots its last recording took and never submitted go back to the ring.
void new_list(List* l, ID3D12PipelineState* initial) {
    if (aa_auto()) {
        aa_drop_jobs(l);
        aa_drop_finals(l);
    }
    ListState& s = state_of(l);
    if (!s.submitted) {
        for (const ListState::RingUse& u : s.ringUses) {
            std::lock_guard<std::mutex> lock(u.heap->ringLock);
            u.heap->ring.release(u.at, u.n);
        }
        for (const std::shared_ptr<Probe>& p : s.probes) drop_probe(p);
    }
    s = ListState{};
    s.gamePso = initial;
    s.profPhase = prof::phase();  // (P2: no stereo draw doubled in this list, the all-or-none switch's off)
    s.doubling = doublingOn.load(std::memory_order_acquire) && !prof::phase_eyes_only(s.profPhase);
    s.split = s.doubling && focusCullMode.load(std::memory_order_relaxed) && !splitOff.load(std::memory_order_relaxed);
    // (the eyes by the flag twin only while the player's periphery texture detail is on: else the game's pipeline,
    // its own mask reads and positions, as before the texture-detail opt-in)
    s.splitEyesTwin = s.split && mipTwins.load(std::memory_order_relaxed) &&
                      periphery_mip_clamp(mipEyes.load(std::memory_order_relaxed)) > 0;
    s.recordGen = recordGenNext.fetch_add(1, std::memory_order_relaxed) + 1;
}
// The list's run of batched ExecuteIndirects ends: the next doubled one opens a new run (its own dispatch, recorded
// after whatever the game does here). `why` counted (EiCut).
void ei_cut(ListState& s, int why) {
    if (!s.eiBatch.open) return;
    if (!eiBatchCuts && why != kEiCutBuffers && why != kEiCutFull) return;
    s.eiBatch.open = false;
    argCuts[why].fetch_add(1, std::memory_order_relaxed);
}

// ---- our fence on each queue the game submits our work on: the heap tail's slots and the probes freed by it ----

struct QueueFence {
    std::atomic<ID3D12CommandQueue*> queue{nullptr};  // (identity only)
    ComPtr<ID3D12Fence> fence;
    std::atomic<uint64_t> value{0};
    SRWLOCK signalLock = SRWLOCK_INIT;  // value taken and signalled as one: the fence only ever rises
};
// Options::ringByFrames: no fence of ours; a submission's slots free kRingFrames frames (xrEndFrame) after it.
constexpr uint64_t kRingFrames = 8;
QueueFence queueFences[DescriptorRing::kQueues];
SRWLOCK queueFenceLock = SRWLOCK_INIT;
std::atomic<bool> queuesFullSaid{false};
int queue_index(ID3D12CommandQueue* q) {
    for (uint32_t i = 0; i < DescriptorRing::kQueues; ++i)
        if (queueFences[i].queue.load(std::memory_order_acquire) == q) return static_cast<int>(i);
    AcquireSRWLockExclusive(&queueFenceLock);
    int found = -1;
    for (uint32_t i = 0; i < DescriptorRing::kQueues && found < 0; ++i) {
        ID3D12CommandQueue* at = queueFences[i].queue.load(std::memory_order_acquire);
        if (at == q) found = static_cast<int>(i);
        if (at) continue;
        ComPtr<ID3D12Device> d;
        Own own;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&d))) ||
            FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&queueFences[i].fence))))
            break;
        queueFences[i].queue.store(q, std::memory_order_release);
        found = static_cast<int>(i);
        logf("d3d12 multiview: post: our fence on queue %p (%u of %u): the heap tail's slots freed as it passes them",
             static_cast<void*>(q), i + 1, DescriptorRing::kQueues);
    }
    ReleaseSRWLockExclusive(&queueFenceLock);
    if (found < 0 && !queuesFullSaid.exchange(true))
        logf(
            "d3d12 multiview: post: work of ours submitted on a %u-th queue (or our fence refused): its heap-tail "
            "slots stay taken (passes go single as the tail fills)",
            DescriptorRing::kQueues + 1);
    return found;
}
void completed_values(uint64_t (&out)[DescriptorRing::kQueues]) {
    if (opts.ringByFrames) {
        const uint64_t now = frames.load(std::memory_order_relaxed);
        for (uint64_t& v : out) v = now > kRingFrames ? now - kRingFrames : 0;
        return;
    }
    for (uint32_t i = 0; i < DescriptorRing::kQueues; ++i) {
        ID3D12Fence* f = queueFences[i].queue.load(std::memory_order_acquire) ? queueFences[i].fence.Get() : nullptr;
        out[i] = f ? f->GetCompletedValue() : 0;
    }
}
// Heap-tail slots for this list's recording (noted in it: stamped when it is submitted). False: still in flight.
bool ring_take(ListState& s, const std::shared_ptr<HeapRec>& heap, uint32_t n, uint32_t& at) {
    uint64_t done[DescriptorRing::kQueues];
    completed_values(done);
    {
        std::lock_guard<std::mutex> lock(heap->ringLock);
        if (!heap->ring.alloc(n, done, at)) return false;
        // (no ExecuteCommandLists hook: stamped now with the frame, freed kRingFrames frames on)
        if (!opts.executeHook) heap->ring.submit(at, n, DescriptorRing::stamp_of(0, frames.load() + 1));
    }
    s.ringUses.push_back({heap, at, n});
    return true;
}

// The GPU profile: a game's direct list timed (and its statistics begun) from its reset to its close.
void prof_list_open(List* l) {
    if (!prof::on()) return;
    ListState& s = state_of(l);
    s.profList = prof::begin(l);
    s.profStats = prof::stats_begin(l);
}
void prof_list_close(List* l, ListState& s) {
    if (!s.profList && !s.profStats) return;
    prof::stats_end(l, s.profStats);
    prof::end(l, s.profList, prof::kGameLists);
    s.profList = s.profStats = 0;
}
// A pair around a piece of our work on a game's list: none inside a render pass (the caller's state).
uint64_t prof_begin(List* l, const ListState& s) {
    return prof::on() && !s.renderPass ? prof::begin(l) : 0;
}

HRESULT STDMETHODCALLTYPE createListHook(ID3D12Device* d, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                         ID3D12CommandAllocator* a, ID3D12PipelineState* p, REFIID riid, void** out) {
    HookClock clock(kHookLists);
    const HRESULT hr = createListOriginal(d, mask, type, a, p, riid, out);
    if (SUCCEEDED(hr) && out && *out && !ownCalls) {
        ComPtr<List> l;  // (the state is keyed by the graphics list interface the hooks see)
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&l)))) {
            new_list(l.Get(), p);
            prof_list_open(l.Get());  // (made open: timed from here)
        }
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE createList1Hook(ID3D12Device4* d, UINT mask, D3D12_COMMAND_LIST_TYPE type,
                                          D3D12_COMMAND_LIST_FLAGS f, REFIID riid, void** out) {
    HookClock clock(kHookLists);
    const HRESULT hr = createList1Original(d, mask, type, f, riid, out);
    if (SUCCEEDED(hr) && out && *out && !ownCalls) {
        ComPtr<List> l;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&l)))) new_list(l.Get(), nullptr);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE resetHook(List* l, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    HookClock clock(kHookLists);
    if (!ownCalls) new_list(l, p);  // (the game's own pipeline: a twin is chosen at a draw)
    const HRESULT hr = resetOriginal(l, a, p);
    if (SUCCEEDED(hr) && !ownCalls) prof_list_open(l);
    return hr;
}

void STDMETHODCALLTYPE psoHook(List* l, ID3D12PipelineState* p) {
    HookClock clock(kHookLists);
    if (!ownCalls) {
        ListState& s = state_of(l);
        s.gamePso = p;
        s.boundTwin = nullptr;
    }
    psoOriginal(l, p);
}

void STDMETHODCALLTYPE rootSigHook(List* l, ID3D12RootSignature* r) {
    HookClock clock(kHookLists);
    rootSigOriginal(l, r);
    if (ownCalls) return;
    ListState& s = state_of(l);
    if (s.gfxRoot != r) {  // (the same one again keeps its arguments)
        std::memset(s.gfxCbv, 0, sizeof(s.gfxCbv));
        std::memset(s.gfxSrv, 0, sizeof(s.gfxSrv));
        std::memset(s.gfxUav, 0, sizeof(s.gfxUav));
        std::memset(s.gfxConstSet, 0, sizeof(s.gfxConstSet));
    }
    s.gfxRoot = r;
    s.cbvSlot = UINT32_MAX;  // (our flag-0 constants bound below)
    std::memset(s.gfxTables, 0, sizeof(s.gfxTables));
    s.gfxUavSet = 0;
    s.rootIndex = UINT32_MAX;
    s.maskIndex = UINT32_MAX;
    s.maskTable = 0;
    s.maskFor = nullptr;
    s.maskInfo.reset();
    uint32_t index;
    if (opts.screenMasks && root_mask_index(r, index)) s.maskIndex = index;
    // Our CBV bound with every root signature that has it (zero constants until a frame: flag 0), so a twin bound
    // later always reads valid memory.
    const D3D12_GPU_VIRTUAL_ADDRESS va = cbv(false);
    if (va && root_index(r, index)) {
        l->SetGraphicsRootConstantBufferView(index, va);
        s.rootIndex = index;
    }
}

// Focus screen masks (below).
bool root_mask_index(ID3D12RootSignature* r, uint32_t& index);
bool mask_producer_divert(ListState& s);
std::shared_ptr<const MaskInfo> per_eye_masks(ID3D12PipelineState* game);
unsigned long long cs_hash(const void* pso);  // (below)
// (ace_multiview_mask_writers) `r`, a resolved slot's texture, written by `how` in list `l`: named once per texture,
// writer and kind (48 lines at most), unless the writer is a known producer (a per-eye producer twin's game pipeline, or
// a compute producer). Tells which pass writes a mask besides its producer when its producer stops being drawn.
void mask_writer_seen(List* l, const ListState&, ID3D12Resource* r, const char* how, const void* pso, bool compute) {
    const int slot = mask_writer_slot(r);
    if (slot < 0 || ownCalls) return;
    auto* p = static_cast<ID3D12PipelineState*>(const_cast<void*>(pso));
    if (p) {
        if (compute && ao_pipe(p)) return;
        if (!compute)
            if (const std::shared_ptr<const MaskInfo> m = per_eye_masks(p); m && m->producer) return;
    }
    static std::mutex saidLock;
    static SeenOnce<uint64_t, 256> writersSaid;
    static uint32_t lines = 0;
    constexpr uint32_t kMostLines = 48;
    {
        const uint64_t key = (reinterpret_cast<uintptr_t>(r) * 1099511628211ull) ^ reinterpret_cast<uintptr_t>(pso) ^
                             (reinterpret_cast<uintptr_t>(how) << 1);
        std::lock_guard<std::mutex> lock(saidLock);
        if (lines >= kMostLines || !writersSaid.first(key)) return;
        ++lines;
    }
    std::pair<uint64_t, uint64_t> h{};
    if (compute) {
        h.first = cs_hash(p);
    } else if (p) {
        AcquireSRWLockShared(&vsHashLock);
        if (const auto it = vsHashes.find(p); it != vsHashes.end()) h = it->second;
        ReleaseSRWLockShared(&vsHashLock);
    }
    D3D12_RESOURCE_DESC d{};
    {
        Own own;
        d = r->GetDesc();
    }
    logf(
        "d3d12 multiview: screen masks: writer: slot %d's texture %p (%llux%u fmt %d) written in frame %llu by %s: "
        "pipeline %p (%s %016llx%s%016llx) in a %s list %p (not its producer)",
        slot, static_cast<void*>(r), static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
        static_cast<unsigned long long>(frames.load(std::memory_order_relaxed) + 1), how, pso, compute ? "cs" : "vs/ps",
        static_cast<unsigned long long>(h.first), compute ? "" : " ",
        compute ? 0ull : static_cast<unsigned long long>(h.second),
        l ? (l->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT ? "direct" : "compute or copy") : "?",
        static_cast<void*>(l));
}
// A dispatch's UAVs in its tables (bounded ranges; a bindless one isn't walked) checked against the resolved masks.
void mask_writer_dispatch(List* l, const ListState& s) {
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape || !step) return;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& t = shape->params[i];
        if (!t.table || t.sampler || !s.computeTables[i]) continue;
        for (const TableShape::SrvRange& r : t.uavRanges) {
            if (r.count == UINT_MAX || r.count > 16) continue;
            for (uint32_t k = 0; k < r.count; ++k) {
                DescRecord d{};
                if (census_descriptor(s.computeTables[i] + UINT64{r.offset + k} * step, d) && d.resource)
                    mask_writer_seen(l, s, d.resource, "a dispatch's UAV", s.gamePso, true);
            }
        }
    }
}
// The resource a render target or depth view names (a room's, or one recorded for masks or the post); null: none.
ID3D12Resource* mask_writer_view(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    View v;
    if (view_of(h, v)) return v.resource;
    PlainRtv p;
    if (mask_rtv(h, p) || any_rtv(h, p)) return p.resource;
    return aa_target_of(h);
}
std::shared_ptr<const MaskInfo> twin_masks(ID3D12PipelineState* game);
struct MaskSwaps {  // a mask producer's tables remade for its focus draw
    UINT param[8] = {};
    UINT64 gpu[8] = {};
    uint32_t n = 0;
    uint32_t unmapped = 0;  // its mapped bindings (by place) read at the eye-atlas UV: not room textures we remake
};
bool mask_producer_begin(List* l, ListState& s, const MaskInfo& m, MaskSwaps& sw, const char*& why);
void mask_producer_end(List* l, ListState& s, const MaskSwaps& sw);
int mask_bind(List* l, ListState& s, const MaskInfo& m, uint32_t slot);
void mask_refused(ListState& s, bool counted = true);
void mask_phase_skip(ListState& s);  // (the GPU profile's P6: a producer not made again, as refused)

// F1b stage 1 (post): a pass's focus pass, planned (post_prepare) after the game's own call, made between post_begin and
// post_end (the game's targets, viewports, scissors and tables put back).
struct PostPlan {
    struct Swap {
        UINT param = 0;
        UINT64 gpu = 0;
    } swaps[8];
    uint32_t nSwaps = 0;
    D3D12_VIEWPORT vp{};
    D3D12_RECT sc{};
    uint32_t groups[3] = {};
    ID3D12Resource* output = nullptr;
    UINT outputMip = 0;      // the output view's mip (a dispatch's UAV; the slice probe reads mip 0 only)
    bool perEyeMay = false;  // kept single as a scene draw, not a post: stage 2 may take it
    uint32_t slot = 0;
    // The final pass: drawn again into our texture (its RTV ours), never into the game's target; the room it reads
    // (the most colour-like: the tonemap input, for the check).
    ID3D12Resource* ours = nullptr;
    ID3D12Resource* input = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE oursRtv{};
    ID3D12Resource* sceneTex = nullptr;  // (the chain off) our scene copy, which it reads in place of the scene colour
    bool tail = false;      // a display tail's pass made again (final_tail): focus_aa's deferred list draws it again
    bool tailLive = false;  // the final pass reads its display tail's slice 1 (not the scene copy)
    // A display tail's pass into a texture that isn't a room (`tailNode`): made again into ours (`tailOurs`), through
    // our RTV (a draw) or our UAV (a dispatch, `tailOursUav`).
    ID3D12Resource* tailNode = nullptr;
    ID3D12Resource* tailOurs = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE tailOursRtv{};
    bool tailOursUav = false;
};
// What became of a draw or dispatch at stage 1.
enum class PostOutcome {
    kNotPost,     // not post territory (a scene draw, or the stage off): stage 2 may take it
    kDoubled,     // made again on slice 1
    kKeptSingle,  // post territory kept single (the log names why): never made again by stage 2
};
bool post_prepare(List* l, ListState& s, bool dispatch, uint32_t vertices, uint32_t instances, const UINT (&groups)[3],
                  PostPlan& plan, bool finalPass = false);
void final_begin(List* l, const PostPlan& plan);
void final_end(List* l, ListState& s, const PostPlan& plan);
void final_publish(List* l, const PostPlan& plan, ID3D12Resource* finalTarget, DXGI_FORMAT copyFormat,
                   bool again = false);
void post_begin(List* l, ListState& s, bool dispatch, const PostPlan& plan);
void post_end(List* l, ListState& s, bool dispatch, const PostPlan& plan);
void probe_before(List* l, ListState& s, const PostPlan& plan, std::shared_ptr<Probe>& probe);
void probe_after(List* l, ListState& s, const PostPlan& plan, std::shared_ptr<Probe>& probe);
void note_lineage(ID3D12Resource* made, ID3D12Resource* room, int how);
void hand_back_from(List* l, ID3D12Resource* const* reads, uint32_t n, ID3D12Resource* room,
                    D3D12_RESOURCE_STATES roomState, bool afterPass);
void hand_back_after(List* l, ListState& s);
void final_from_copy(List* l, ID3D12Resource* dst, ID3D12Resource* src, D3D12_RESOURCE_STATES srcState,
                     const char* what);
thread_local int passing = 0;  // our focus pass in progress on this thread: a wrapping layer's hooks pass through
struct Passing {
    Passing() { ++passing; }
    ~Passing() { --passing; }
};
// After the game's own call: its focus pass on slice 1 when post_prepare plans one (`again` repeats the call).
void aa_final_site(List* l, ListState& s, ID3D12Resource* colour);  // (focus_aa's final-pass trigger, below)
bool aa_capture_final(List* l, ListState& s, const PostPlan& plan);  // (focus_aa's deferred redraw, below)
void aa_capture_tail(List* l, ListState& s, const PostPlan& plan);   // (... and the display tail's passes)
template <typename Again>
bool per_eye_after(List* l, ListState& s, Again again);  // (stage 2: below)
template <typename Again>
bool mask_plain_producer(List* l, ListState& s, Again again);  // (focus screen masks: below)
template <typename Again>
PostOutcome post_after(List* l, ListState& s, bool dispatch, uint32_t vertices, uint32_t instances,
                       const UINT (&groups)[3], Again again) {
    if (passing || ownCalls) return PostOutcome::kNotPost;
    s.postWhy = nullptr;  // (set when stage 1 keeps this one single: its write is slice 0's only)
    s.postFrom = nullptr;
    s.writesKnown = false;  // (set when its tables were read whole: every room texture it writes known)
    // The final pass: a full-screen draw into one plain display-format target (the swap chain image), no room bound.
    const bool finalPass =
        !dispatch && !s.stereo && !s.roomTargets && s.finalTarget.resource && full_screen_draw(vertices, instances);
    // Focus screen masks: a mask producer over one eye goes to stage 2 (its per-eye twin draws its focus view); noted
    // as slice 0's write unless that draws it.
    if (!dispatch && !finalPass && !s.stereo && s.roomTargets && full_screen_draw(vertices, instances) &&
        mask_producer_divert(s)) {
        // (drawn by its per-eye twin into the focus view; refused, it goes on to stage 1 as without the masks)
        if (per_eye_after(l, s, [&] {
                PostPlan none;
                again(none);
            }))
            return PostOutcome::kDoubled;
    }
    // ... and one over one eye of a mask that isn't a room (drawn at its own scale): its focus view into our texture.
    if (!dispatch && !finalPass && !s.stereo && !s.roomTargets && s.maskRt.resource &&
        full_screen_draw(vertices, instances) && mask_plain_producer(l, s, [&] {
            PostPlan none;
            again(none);
        }))
        return PostOutcome::kNotPost;  // (the game's target isn't a room: nothing more to note)
    // (the chain off: a full-screen draw into one target that isn't a room, no depth: a display tail's candidate, its
    // reads and write recorded in the pass graph)
    const bool plainTarget = !dispatch && !finalPass && !s.stereo && !s.roomTargets && s.plainRt.resource &&
                             !opts.postChain && full_screen_draw(vertices, instances);
    if (!dispatch && !finalPass && !plainTarget &&
        (s.stereo || !s.roomTargets || !full_screen_draw(vertices, instances)))
        return PostOutcome::kNotPost;  // (a scene draw: per-eye territory; the cheap test first, every draw comes here)
    if (!(opts.stages & kStagePost)) return PostOutcome::kNotPost;
    if (prof::phase_no_post(s.profPhase)) {  // (the GPU profile's P2/P3: post and the final pass not made again)
        s.postWhy = "the GPU profile's phase without post (mv12_gpu_profile)";
        return plainTarget ? PostOutcome::kNotPost : PostOutcome::kKeptSingle;
    }
    Passing p;
    PostPlan plan;
    const uint64_t timed = prof_begin(l, s);  // (post_prepare's own GPU work, veils and slice fills, counted in)
    if (!post_prepare(l, s, dispatch, vertices, instances, groups, plan, finalPass))
        return (plan.perEyeMay && !finalPass) || plainTarget ? PostOutcome::kNotPost : PostOutcome::kKeptSingle;
    if (finalPass) {
        // (FSR mode: the focus views anti-aliased into slice 1 before it is read; not into a display tail's room)
        if (!plan.tailLive) aa_final_site(l, s, plan.input);
        // The final pass drawn again here as before (the focus image always exists); with focus_aa's triggers also
        // captured for our deferred list, which draws it again over our texture after the game's whole submission
        // (with the focus AA in slice 1) when every state is exact; a frame it refuses keeps this one.
        if (aa_auto()) aa_capture_final(l, s, plan);
        final_begin(l, plan);
        again(plan);
        final_end(l, s, plan);
        prof::end(l, timed, prof::kFinalInList);
        return PostOutcome::kDoubled;
    }
    std::shared_ptr<Probe> probe;
    if (dispatch) probe_before(l, s, plan, probe);
    if (plan.tail && !dispatch && aa_auto()) aa_capture_tail(l, s, plan);
    post_begin(l, s, dispatch, plan);
    again(plan);
    post_end(l, s, dispatch, plan);
    if (probe) probe_after(l, s, plan, probe);
    prof::end(l, timed, prof::kPost);
    return PostOutcome::kDoubled;
}

// F1b stage 2: a draw outside a stereo pass into room targets over exactly one eye, made again into that eye's focus
// view by its per-eye twin (two viewports: the eye, its focus view; the eye's own constants, flag 1). The game's
// pipeline, viewports, scissors and flag-0 constants put back after. Never a draw that may write a UAV (its shaders
// declare one, or, not known, its root signature binds one: an OIT list, a counter written twice is wrong).
int per_eye_twin(ID3D12PipelineState* pso, ID3D12PipelineState*& twin, bool& refused, int& writesUav);
bool geometry_now(Geometry& g);
void per_eye_said(ID3D12PipelineState* pso, int eye, const char* what);
std::shared_ptr<const RootShape> shape_of(ID3D12RootSignature* r);
template <typename Again>
bool per_eye_after(List* l, ListState& s, Again again) {
    if (passing || ownCalls || !(opts.stages & kStagePerEye) || s.stereo || !s.roomTargets || s.vpN != 1 ||
        !s.gamePso || s.rootIndex == UINT32_MAX || !is_active() || !opts.secondDraw ||
        prof::phase_eyes_only(s.profPhase))
        return false;
    Geometry g;
    int eye = 0;
    if (!geometry_now(g) || !eye_of_viewport(g, s.vps[0], eye)) return false;
    ID3D12PipelineState* twin = nullptr;
    bool refused = false;
    int writesUav = -1;
    const int k = per_eye_twin(s.gamePso, twin, refused, writesUav);
    if (writesUav == 1) {
        bump(kPerEyeUavKept);
        {
            per_eye_said(s.gamePso, eye, "its shaders declare a UAV (written twice would be wrong): eye only");
            return false;
        }
    }
    if (writesUav < 0) {  // (not known from its shaders: its root signature and what is bound)
        const std::shared_ptr<const RootShape> shape = s.gfxRoot ? shape_of(s.gfxRoot) : nullptr;
        if (!shape || draw_may_write_uav(*shape, s.gfxTables, s.gfxUavSet)) {
            bump(kPerEyeUavKept);
            {
                per_eye_said(s.gamePso, eye,
                             shape ? "its root signature binds a UAV (or the heap) and its shaders don't say: eye only"
                                   : "its root signature wasn't seen made: eye only");
                return false;
            }
        }
    }
    if (k != 2) {
        if (k == 1) bump(kPerEyeWaiting);
        per_eye_said(s.gamePso, eye,
                     k == 0    ? "no per-eye twin kept (not a VS/PS pipeline, its root signature without "
                                 "our parameter, or past the memory cap): eye only"
                     : refused ? "its per-eye twin refused (the line above says why): eye only"
                               : "its per-eye twin queued: eye only until it lands");
        return false;
    }
    if (opts.screenMasks && prof::phase_no_masks(s.profPhase))  // (the GPU profile's P6: no producer made again)
        if (const std::shared_ptr<const MaskInfo> m = per_eye_masks(s.gamePso); m && m->producer)
            return mask_phase_skip(s), false;
    Passing p;
    const uint64_t timed = prof_begin(l, s);
    const uint32_t slot = frameSlot.load(std::memory_order_acquire);
    // Focus screen masks: a mask producer's tables with slice-1 views (put back after); a twin reading masks with our
    // table (its indices copied first: a dispatch, before the twin is bound).
    const std::shared_ptr<const MaskInfo> masks = opts.screenMasks ? per_eye_masks(s.gamePso) : nullptr;
    MaskSwaps swapsAt;
    MaskSwaps* swaps = nullptr;
    // (no table of ours in the bound heap, or no slot resolvable now: the eye masks, through the no-mask constants)
    const bool masksOn = !(masks && !masks->reads.empty()) || mask_bind(l, s, *masks, slot) == 2;
    if (masks && masks->producer) {
        swaps = &swapsAt;
        const char* why = nullptr;
        if (!mask_producer_begin(l, s, *masks, *swaps, why)) {
            mask_refused(s);
            per_eye_said(s.gamePso, eye, why);
            if (say(kSayMaskRefused, 32))
                logf(
                    "d3d12 multiview: screen masks: pipeline %p, a mask producer, not made again into the %s eye's "
                    "focus view: %s",
                    static_cast<void*>(s.gamePso), eye ? "right" : "left", why);
            return false;
        }
        if (say(kSayMaskProducer, 4))
            logf(
                "d3d12 multiview: screen masks: pipeline %p, a mask producer, made again into the %s eye's focus view "
                "(its eye-atlas reads from slice 1 at the focus view's UV)",
                static_cast<void*>(s.gamePso), eye ? "right" : "left");
    }
    const D3D12_VIEWPORT v[2] = {s.vps[0], focus_viewport(g, eye, s.vps[0].MinDepth, s.vps[0].MaxDepth)};
    const D3D12_RECT eyeRect =
        s.scN ? s.scs[0]
              : D3D12_RECT{static_cast<LONG>(v[0].TopLeftX), 0, static_cast<LONG>(v[0].TopLeftX + v[0].Width),
                           static_cast<LONG>(v[0].Height)};
    const D3D12_RECT r[2] = {eyeRect,
                             {static_cast<LONG>(v[1].TopLeftX), 0, static_cast<LONG>(v[1].TopLeftX + v[1].Width),
                              static_cast<LONG>(v[1].Height)}};
    psoOriginal(l, twin);
    viewportsOriginal(l, 2, v);
    scissorsOriginal(l, 2, r);
    l->SetGraphicsRootConstantBufferView(
        s.rootIndex, swaps ? per_eye_producer_cbv(slot, eye, swaps->unmapped) : per_eye_cbv(slot, eye, masksOn));
    again();
    if (swaps) mask_producer_end(l, s, *swaps);
    prof::end(l, timed, swaps ? prof::kMaskProducer : prof::kPerEye);
    l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv(false));
    s.cbvSlot = UINT32_MAX;
    psoOriginal(l, s.gamePso);
    viewportsOriginal(l, s.vpN, s.vps);
    scissorsOriginal(l, s.scN ? s.scN : 1, s.scN ? s.scs : &eyeRect);
    s.focusSlot = slot;
    ++s.passFocusDraws;
    bump(kPerEyeDoubled);
    per_eye_said(s.gamePso, eye, "made again into its eye's focus view");
    return true;
}

// ---- the census: draws in a stereo pass that get no focus pass, by pipeline (options.census) ----

struct CensusEntry {
    uint64_t draws = 0, indirect = 0;
    uint32_t instancesMin = UINT32_MAX, instancesMax = 0;
    PipeKind kind = kPipeNeverSeen;
};
SRWLOCK censusLock = SRWLOCK_INIT;
std::unordered_map<ID3D12PipelineState*, CensusEntry> census;  // this second's

void note_no_twin(ID3D12PipelineState* pso, PipeKind kind, uint32_t instances /* UINT32_MAX: indirect */) {
    switch (kind) {
        case kPipeNotStereo:
        case kPipeNotCopied:
            bump(kNoTwinNotStereoVs);
            break;
        case kPipeRootRefused:
            bump(kNoTwinRootRefused);
            break;
        case kPipeNeverSeen:
            bump(kNoTwinNeverSeen);
            break;
        case kPipeTwin:
            bump(kNoTwinPending);
            break;
        case kPipeTwinRefused:
            bump(kNoTwinRefused);
            break;
    }
    if (!opts.census || !pso) return;
    AcquireSRWLockExclusive(&censusLock);
    CensusEntry& e = census[pso];
    e.kind = kind;
    if (instances == UINT32_MAX) {
        ++e.indirect;
    } else {
        ++e.draws;
        e.instancesMin = std::min(e.instancesMin, instances);
        e.instancesMax = std::max(e.instancesMax, instances);
    }
    ReleaseSRWLockExclusive(&censusLock);
}

const char* kind_name(PipeKind k) {
    switch (k) {
        case kPipeNeverSeen:
            return "never seen made";
        case kPipeNotStereo:
            return "not a stereo vertex shader";
        case kPipeRootRefused:
            return "root signature without our parameter";
        case kPipeTwin:
            return "twin not made yet";
        case kPipeTwinRefused:
            return "twin refused";
        case kPipeNotCopied:
            return "desc not copied (an unknown subobject or other stages)";
    }
    return "?";
}

std::string pipeline_name(ID3D12PipelineState* p) {
    wchar_t name[96] = {};
    UINT size = sizeof(name) - sizeof(wchar_t);
    if (FAILED(p->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name))) return "unnamed";
    std::string out;
    for (const wchar_t* c = name; *c; ++c) out += *c < 128 ? static_cast<char>(*c) : '?';
    return out.empty() ? "unnamed" : out;
}

void census_log() {
    std::vector<std::pair<ID3D12PipelineState*, CensusEntry>> rows;
    AcquireSRWLockExclusive(&censusLock);
    rows.assign(census.begin(), census.end());
    census.clear();
    ReleaseSRWLockExclusive(&censusLock);
    if (rows.empty()) return;
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.second.draws + a.second.indirect > b.second.draws + b.second.indirect;
    });
    const size_t shown = std::min<size_t>(rows.size(), 12);
    for (size_t i = 0; i < shown; ++i) {
        const CensusEntry& e = rows[i].second;
        // (a pipeline of the last second: the game keeps those it draws with alive, so its name is still there)
        logf(
            "d3d12 multiview: census: pipeline %p '%s': %llu draw(s) (instances %u-%u) + %llu indirect in stereo "
            "passes, no focus "
            "pass: %s",
            static_cast<void*>(rows[i].first), pipeline_name(rows[i].first).c_str(),
            static_cast<unsigned long long>(e.draws), e.draws ? e.instancesMin : 0, e.instancesMax,
            static_cast<unsigned long long>(e.indirect), kind_name(e.kind));
    }
    if (rows.size() > shown) logf("d3d12 multiview: census: and %zu more pipeline(s)", rows.size() - shown);
}

// The room census: draws into room targets outside a stereo pass (per-eye passes, a whole-target post or composite), by
// pipeline: what F1b's focus post and per-eye passes have to cover. Each second, with the stereo census.
bool geometry_now(Geometry& g);
struct RoomDrawEntry {
    uint64_t draws = 0;
    uint32_t instancesMin = UINT32_MAX, instancesMax = 0, vpCount = 0;
    D3D12_VIEWPORT vp0{};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint8_t rts = 0;
    bool depth = false;
};
SRWLOCK roomCensusLock = SRWLOCK_INIT;
std::unordered_map<ID3D12PipelineState*, RoomDrawEntry> roomCensus;

void note_room_draw(const ListState& s, uint32_t instances) {
    AcquireSRWLockExclusive(&roomCensusLock);
    RoomDrawEntry& e = roomCensus[s.gamePso];
    ++e.draws;
    if (instances != UINT32_MAX) {
        e.instancesMin = std::min(e.instancesMin, instances);
        e.instancesMax = std::max(e.instancesMax, instances);
    }
    e.vpCount = s.vpCount;
    e.vp0 = s.vp0;
    e.format = s.roomFormat;
    e.rts = s.roomRts;
    e.depth = s.roomDepth;
    ReleaseSRWLockExclusive(&roomCensusLock);
}

}  // namespace
bool room_census_first(RoomCensusRow& out) {
    AcquireSRWLockShared(&roomCensusLock);
    bool found = false;
    for (const auto& [p, e] : roomCensus)
        if (!found || e.draws > out.draws) {
            out = {e.draws, e.vpCount, e.rts};
            found = true;
        }
    ReleaseSRWLockShared(&roomCensusLock);
    return found;
}
namespace {

void room_census_log() {
    std::vector<std::pair<ID3D12PipelineState*, RoomDrawEntry>> rows;
    AcquireSRWLockExclusive(&roomCensusLock);
    rows.assign(roomCensus.begin(), roomCensus.end());
    roomCensus.clear();
    ReleaseSRWLockExclusive(&roomCensusLock);
    if (rows.empty()) return;
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.draws > b.second.draws; });
    Geometry g;
    const bool known = geometry_now(g);
    const size_t shown = std::min<size_t>(rows.size(), 16);
    for (size_t i = 0; i < shown; ++i) {
        const RoomDrawEntry& e = rows[i].second;
        std::pair<uint64_t, uint64_t> h{};
        AcquireSRWLockShared(&vsHashLock);
        if (const auto it = vsHashes.find(rows[i].first); it != vsHashes.end()) h = it->second;
        ReleaseSRWLockShared(&vsHashLock);
        const char* scope = "other";
        if (known && e.vpCount == 1 && e.vp0.Width >= 2.0f * g.eyeW - 1)
            scope = "the whole atlas";
        else if (known && e.vpCount == 1 && std::fabs(e.vp0.Width - g.eyeW) < 1.0f)
            scope = e.vp0.TopLeftX < 1.0f ? "the left eye" : "the right eye";
        else if (known && e.vpCount == 1 && e.vp0.Width < g.eyeW)
            scope = "part of an eye";
        logf(
            "d3d12 multiview: room census: pipeline %p vs %016llx ps %016llx: %llu draw(s) (instances %u-%u) into %u "
            "room colour target(s)%s fmt %d, %u viewport(s), the first %.0f,%.0f %.0fx%.0f (%s): no focus pass",
            static_cast<void*>(rows[i].first), static_cast<unsigned long long>(h.first),
            static_cast<unsigned long long>(h.second), static_cast<unsigned long long>(e.draws),
            e.instancesMin == UINT32_MAX ? 0 : e.instancesMin, e.instancesMax, e.rts, e.depth ? " + room depth" : "",
            static_cast<int>(e.format), e.vpCount, e.vp0.TopLeftX, e.vp0.TopLeftY, e.vp0.Width, e.vp0.Height, scope);
    }
    if (rows.size() > shown) logf("d3d12 multiview: room census: and %zu more pipeline(s)", rows.size() - shown);
}

// ---- the table census (opts.census): passes that touch room textures outside a stereo pass, by their tables ----

// What one pass's tables and targets name (max over its calls this second), by pipeline. F1b's option A doubles on
// slice 1 only passes whose outputs are all room textures and whose room reads go through tables (not bindless).
// The census runs on one sample frame every kCensusEvery ms, scanning each (pipeline, root signature) pair once a
// session, within a budget of our own time per sample frame (F1b run 6: a scan at every draw made ACE's frames 40 ms).
// Outside a sample frame a draw or dispatch costs the census one atomic load.
constexpr ULONGLONG kCensusEvery = 5000;
double censusBudgetMs = 0.5;
std::atomic<uint64_t> censusFrame{0};   // the sample frame's number (0: none)
std::atomic<uint64_t> censusSample{0};  // each sample frame's own number (the per-thread repeat caches restart)
std::atomic<bool> censusSpent{false};   // the sample frame's budget used up
std::atomic<uint64_t> censusTicks{0};
std::atomic<uint32_t> censusScanned{0}, censusSkipped{0}, censusRepeats{0};
SRWLOCK censusSeenLock = SRWLOCK_INIT;
std::unordered_set<uint64_t> censusSeen;  // (pipeline, root signature) pairs scanned this session

bool census_sampling() {
    const uint64_t f = censusFrame.load(std::memory_order_relaxed);
    return f && f == frames.load(std::memory_order_relaxed) && !censusSpent.load(std::memory_order_relaxed);
}
// The same pair as one of this thread's last calls (a pass's draws mostly are): counted, no lock, no clock.
bool census_repeat(const void* pso, const void* root) {
    thread_local uint64_t last[4] = {};  // (a few: wrapped lists, e.g. a debug layer's, alternate two pairs)
    thread_local uint32_t next = 0;
    thread_local uint64_t sample = 0;  // (each sample frame starts the cache afresh)
    const uint64_t now = censusSample.load(std::memory_order_relaxed);
    if (sample != now) {
        sample = now;
        std::memset(last, 0, sizeof(last));
    }
    const uint64_t key = reinterpret_cast<uint64_t>(pso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(root);
    for (const uint64_t k : last)
        if (k == key) {
            censusRepeats.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    last[next++ & 3] = key;
    return false;
}
// The first sight of a pair this session (and a budget left): scan it.
bool census_take(const void* pso, const void* root) {
    const uint64_t key = reinterpret_cast<uint64_t>(pso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(root);
    AcquireSRWLockExclusive(&censusSeenLock);
    const bool first = censusSeen.insert(key).second;
    ReleaseSRWLockExclusive(&censusSeenLock);
    if (!first) censusRepeats.fetch_add(1, std::memory_order_relaxed);
    return first;
}
void census_spend(int64_t t0) {
    const uint64_t t = censusTicks.fetch_add(static_cast<uint64_t>(ticks() - t0)) + static_cast<uint64_t>(ticks() - t0);
    if (ms(t) > censusBudgetMs) censusSpent.store(true, std::memory_order_relaxed);
}

struct PassEntry {
    uint64_t draws = 0, dispatches = 0;
    uint32_t roomSrv = 0, roomUav = 0, otherSrv = 0, otherUav = 0, unknown = 0, unbounded = 0;
    uint32_t roomRts = 0, otherRts = 0;
    bool roomDepth = false;
    uint32_t otherUavW = 0, otherUavH = 0, otherUavFormat = 0, groups[3] = {};
};
SRWLOCK passCensusLock = SRWLOCK_INIT;
std::unordered_map<ID3D12PipelineState*, PassEntry> passCensus;

PassEntry scan_tables(ID3D12RootSignature* root, const UINT64* tables) {
    PassEntry e;
    const std::shared_ptr<const RootShape> shape = root ? shape_of(root) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape || !step) return e;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& t = shape->params[i];
        if (!t.table || t.sampler || !tables[i]) continue;
        if (t.unbounded) ++e.unbounded;
        for (uint32_t k = 0; k < t.count; ++k) {
            if (!(t.used >> k & 1)) continue;
            DescRecord d;
            if (!census_descriptor(tables[i] + static_cast<UINT64>(k) * step, d)) {
                ++e.unknown;
                continue;
            }
            if (d.kind == 3) continue;  // (a CBV)
            const bool room = room_of(d.resource);
            if (d.kind == 1) {
                ++(room ? e.roomSrv : e.otherSrv);
            } else if (room) {
                ++e.roomUav;
            } else {
                ++e.otherUav;
                if (static_cast<uint64_t>(d.w) * d.h > static_cast<uint64_t>(e.otherUavW) * e.otherUavH) {
                    e.otherUavW = d.w;
                    e.otherUavH = d.h;
                    e.otherUavFormat = static_cast<uint32_t>(d.format);
                }
            }
        }
    }
    return e;
}

void note_pass(ID3D12PipelineState* pso, const PassEntry& one, bool dispatch, const UINT (&groups)[3]) {
    if (!one.roomSrv && !one.roomUav && !one.roomRts && !one.roomDepth) return;  // (touches no room texture)
    AcquireSRWLockExclusive(&passCensusLock);
    PassEntry& e = passCensus[pso];
    ++(dispatch ? e.dispatches : e.draws);
    e.roomSrv = std::max(e.roomSrv, one.roomSrv);
    e.roomUav = std::max(e.roomUav, one.roomUav);
    e.otherSrv = std::max(e.otherSrv, one.otherSrv);
    e.otherUav = std::max(e.otherUav, one.otherUav);
    e.unknown = std::max(e.unknown, one.unknown);
    e.unbounded = std::max(e.unbounded, one.unbounded);
    e.roomRts = std::max(e.roomRts, one.roomRts);
    e.otherRts = std::max(e.otherRts, one.otherRts);
    e.roomDepth |= one.roomDepth;
    if (static_cast<uint64_t>(one.otherUavW) * one.otherUavH >= static_cast<uint64_t>(e.otherUavW) * e.otherUavH) {
        e.otherUavW = one.otherUavW;
        e.otherUavH = one.otherUavH;
        e.otherUavFormat = one.otherUavFormat;
    }
    if (dispatch) std::memcpy(e.groups, groups, sizeof(e.groups));
    ReleaseSRWLockExclusive(&passCensusLock);
}

// A draw outside a stereo pass, or a dispatch: its tables and targets into the table census.
void census_draw(const ListState& s) {
    PassEntry one = scan_tables(s.gfxRoot, s.gfxTables);
    one.roomRts = s.roomTargets ? s.roomRts : 0;
    one.roomDepth = s.roomTargets && s.roomDepth;
    one.otherRts = s.otherRts;
    const UINT none[3] = {};
    note_pass(s.gamePso, one, false, none);
}

void table_census_log() {
    std::vector<std::pair<ID3D12PipelineState*, PassEntry>> rows;
    AcquireSRWLockExclusive(&passCensusLock);
    rows.assign(passCensus.begin(), passCensus.end());
    passCensus.clear();
    ReleaseSRWLockExclusive(&passCensusLock);
    if (!rows.empty()) {
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.second.draws + a.second.dispatches > b.second.draws + b.second.dispatches;
        });
        const size_t shown = std::min<size_t>(rows.size(), 24);
        for (size_t i = 0; i < shown; ++i) {
            const PassEntry& e = rows[i].second;
            std::pair<uint64_t, uint64_t> h{};
            AcquireSRWLockShared(&vsHashLock);
            if (const auto it = vsHashes.find(rows[i].first); it != vsHashes.end()) h = it->second;
            ReleaseSRWLockShared(&vsHashLock);
            const bool writesRoom = e.roomUav || e.roomRts || e.roomDepth;
            const char* reading =
                e.otherUav || (e.otherRts && !e.dispatches) ? "writes a non-room output: never doubled"
                : !writesRoom                               ? "reads a room texture, writes none"
                : !e.roomSrv && e.unbounded ? "room out, its room reads may be bindless (none in its tables)"
                                            : "room in, room out: doubled on slice 1 (option A)";
            logf(
                "d3d12 multiview: table census: pipeline %p %016llx %016llx: %llu draw(s), %llu dispatch(es) (last "
                "%ux%ux%u groups); tables: room SRV %u, room UAV %u, other SRV %u, other UAV %u (largest %ux%u fmt "
                "%u), "
                "not recorded %u, unbounded %u; targets: room colour %u%s, other %u -> %s",
                static_cast<void*>(rows[i].first), static_cast<unsigned long long>(h.first),
                static_cast<unsigned long long>(h.second), static_cast<unsigned long long>(e.draws),
                static_cast<unsigned long long>(e.dispatches), e.groups[0], e.groups[1], e.groups[2], e.roomSrv,
                e.roomUav, e.otherSrv, e.otherUav, e.otherUavW, e.otherUavH, e.otherUavFormat, e.unknown, e.unbounded,
                e.roomRts, e.roomDepth ? " + depth" : "", e.otherRts, reading);
        }
        if (rows.size() > shown) logf("d3d12 multiview: table census: and %zu more pipeline(s)", rows.size() - shown);
    }
    logf("d3d12 multiview: table census: %llu descriptors followed through copies, %llu in copies too big to follow",
         static_cast<unsigned long long>(descCopied.exchange(0)),
         static_cast<unsigned long long>(descUntracked.exchange(0)));
}

// The copy census: CopyTextureRegion from or into a room texture (ACE 0.10's per-view DLSS inputs are such copies).
struct CopyEntry {
    uint64_t n = 0;
};
SRWLOCK copyCensusLock = SRWLOCK_INIT;
std::unordered_map<std::string, CopyEntry> copyCensus;

std::shared_ptr<const RootShape> shape_of(ID3D12RootSignature* r);
// A dispatch of the packing pass: its constant buffer's root CBV (by the shader's binding) taken for this frame; one
// that isn't a root CBV, or not set, is refused (logged once).
void packing_capture(const ListState& s) {
    const std::shared_ptr<const PackingPass> pp = packing_of(s.gamePso);
    if (!pp) return;
    const char* why = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    if (!shape) {
        why = "its root signature's shape isn't known";
    } else {
        int param = -1;
        for (size_t i = 0; i < shape->params.size() && i < 64; ++i)
            if (shape->params[i].rootCbv && shape->params[i].cbvReg == pp->enc.cbReg &&
                shape->params[i].cbvSpace == pp->enc.cbSpace)
                param = static_cast<int>(i);
        if (param < 0)
            why = "its constant buffer isn't a root CBV of its root signature";
        else if (s.computeKind[param] != 3 || !s.computeVa[param])
            why = "its root CBV isn't set";
        else
            va = s.computeVa[param];
    }
    if (why) {
        if (say(kSayFocusAaCamera, 4))
            logf("d3d12 multiview: focus aa: the packing pass's dispatch (pipeline %p) not taken: %s", s.gamePso, why);
        return;
    }
    const uint64_t now = frames.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(packingCapture.lock);
    if (packingCapture.frame != now || packingCapture.pso != s.gamePso) packingCapture.n = 0;
    packingCapture.frame = now;
    packingCapture.pso = s.gamePso;
    if (packingCapture.n < 2) packingCapture.va[packingCapture.n] = va;
    ++packingCapture.n;
}
void cull_after_dispatch(List* l, ListState& s, UINT x, UINT y, UINT z);  // (focus culling, below)
bool cull_focus_ei(List* l, ListState& s, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args, UINT64 argOffset,
                   ID3D12Resource* count, UINT64 countOffset);
void cull_barriers(List* l, ListState& s, UINT n, const D3D12_RESOURCE_BARRIER* b);
void cull_indirect(ListState& s);
void cull_clear(ListState& s, ID3D12Resource* r, const char* what);
void cull_immediate(ListState& s, D3D12_GPU_VIRTUAL_ADDRESS va);
void cull_copy(List* l, ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src, UINT64 srcOffset, UINT64 bytes,
               bool whole);
void ao_dispatch(List* l, ListState& s, UINT x, UINT y, UINT z);  // (focus screen masks' diagnostics)
void STDMETHODCALLTYPE dispatchHook(List* l, UINT x, UINT y, UINT z) {
    HookClock clock(kHookLists);
    if (ownCalls || passing) return dispatchOriginal(l, x, y, z);
    ei_cut(state_of(l), kEiCutWrite);
    if (opts.census) {
        const ListState& s = state_of(l);
        const UINT groups[3] = {x, y, z};
        if (census_sampling() && !census_repeat(s.gamePso, s.computeRoot)) {  // (the lookup counts in the budget)
            const int64_t t0 = ticks();
            if (census_take(s.gamePso, s.computeRoot)) {
                note_pass(s.gamePso, scan_tables(s.computeRoot, s.computeTables), true, groups);
                censusScanned.fetch_add(1, std::memory_order_relaxed);
            }
            census_spend(t0);
        } else if (censusSpent.load(std::memory_order_relaxed) &&
                   censusFrame.load(std::memory_order_relaxed) == frames.load(std::memory_order_relaxed)) {
            censusSkipped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    {
        Passing p;  // (a wrapping layer's own hook below ours passes it through)
        dispatchOriginal(l, x, y, z);
    }
    const UINT groups[3] = {x, y, z};
    ListState& s = state_of(l);
    if (aa_auto() && packingFound.load(std::memory_order_relaxed)) packing_capture(s);
    s.writesKnown = false;
    post_after(l, s, true, 0, 0, groups,
               [&](const PostPlan& plan) { dispatchOriginal(l, plan.groups[0], plan.groups[1], plan.groups[2]); });
    if (!s.writesKnown) unknownWrites.fetch_add(1, std::memory_order_relaxed);  // (it may write a room unseen)
    hand_back_after(l, s);
    cull_after_dispatch(l, s, x, y, z);  // (focus culling: the game's culling again into ours)
    if (opts.screenMasks) ao_dispatch(l, s, x, y, z);  // (focus screen masks: a compute producer's dispatch named)
    if (mask_writers_on()) mask_writer_dispatch(l, s);
}
void STDMETHODCALLTYPE computeRootSigHook(List* l, ID3D12RootSignature* r) {
    HookClock clock(kHookLists);
    if (!ownCalls) {
        ListState& s = state_of(l);
        // (the same root signature set again keeps its bindings, D3D12's rule: so do our records of them)
        if (r != s.computeRoot) {
            s.computeRoot = r;
            std::memset(s.computeTables, 0, sizeof(s.computeTables));
            std::memset(s.computeKind, 0, sizeof(s.computeKind));
            std::memset(s.constSet, 0, sizeof(s.constSet));
            s.computeUavSet = 0;
        }
    }
    computeRootSigOriginal(l, r);
}
// The compute root arguments (F1b: put back after the veil resample) and root UAVs (a pass writing a buffer).
using Const1Fn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT);
using ConstsFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, const void*, UINT);
using RootVaFn = void(STDMETHODCALLTYPE*)(List*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
Const1Fn computeConst1Original;
ConstsFn computeConstsOriginal;
RootVaFn computeCbvOriginal, computeSrvOriginal, computeUavOriginal, gfxUavOriginal;
void note_consts(List* l, UINT index, UINT n, const void* data, UINT offset) {
    if (ownCalls || index >= 64 || offset >= 64 || !data) return;
    ListState& s = state_of(l);
    if (!s.consts) s.consts.reset(new uint32_t[64 * 64]());
    n = std::min<UINT>(n, 64 - offset);
    std::memcpy(&s.consts[index * 64 + offset], data, n * 4);
    for (UINT i = 0; i < n; ++i) s.constSet[index] |= 1ull << (offset + i);
    s.computeKind[index] = 2;
}
void STDMETHODCALLTYPE computeConst1Hook(List* l, UINT index, UINT value, UINT offset) {
    note_consts(l, index, 1, &value, offset);
    computeConst1Original(l, index, value, offset);
}
void STDMETHODCALLTYPE computeConstsHook(List* l, UINT index, UINT n, const void* data, UINT offset) {
    note_consts(l, index, n, data, offset);
    computeConstsOriginal(l, index, n, data, offset);
}
void note_root_va(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va, uint8_t kind) {
    if (ownCalls || index >= 64) return;
    ListState& s = state_of(l);
    s.computeKind[index] = kind;
    s.computeVa[index] = va;
    if (kind == 5) s.computeUavSet |= 1ull << index;
}
void STDMETHODCALLTYPE computeCbvHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    note_root_va(l, index, va, 3);
    computeCbvOriginal(l, index, va);
}
void STDMETHODCALLTYPE computeSrvHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    note_root_va(l, index, va, 4);
    computeSrvOriginal(l, index, va);
}
void STDMETHODCALLTYPE computeUavHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    note_root_va(l, index, va, 5);
    computeUavOriginal(l, index, va);
}
// focus_aa: the game's graphics root CBVs and descriptor heaps, recorded (its projections read; put back after ours).
using HeapsFn = void(STDMETHODCALLTYPE*)(List*, UINT, ID3D12DescriptorHeap* const*);
HeapsFn heapsOriginal;
RootVaFn gfxCbvOriginal;
void STDMETHODCALLTYPE gfxCbvHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!ownCalls && index < 64) state_of(l).gfxCbv[index] = va;
    gfxCbvOriginal(l, index, va);
}
void STDMETHODCALLTYPE heapsHook(List* l, UINT n, ID3D12DescriptorHeap* const* h) {
    if (!ownCalls && h) {
        ListState& s = state_of(l);
        s.heapN = std::min<UINT>(n, 2);
        for (UINT i = 0; i < s.heapN; ++i) s.heaps[i] = h[i];
        s.maskTable = 0;  // (focus screen masks: our table set again in the heap now set)
        s.maskHeapGpu = 0;
    }
    heapsOriginal(l, n, h);
}
bool aa_note_copy(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, const D3D12_TEXTURE_COPY_LOCATION* src,
                  const D3D12_BOX* box, bool fromRoom, bool intoRoom);
void STDMETHODCALLTYPE gfxUavHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!ownCalls && index < 64) {
        ListState& s = state_of(l);
        s.gfxUavSet |= 1ull << index;
        s.gfxUav[index] = va;
    }
    gfxUavOriginal(l, index, va);
}
// focus_aa's deferred redraw: graphics root constants and SRVs, the input assembler's state (hooked only while
// focus_aa's triggers run; their own time counted for the per-second line).
std::atomic<uint64_t> aaStateCalls{0}, aaStateTicks{0};
// One call in 64 timed and counted (x64): the clock itself costs more than the hooks it measures.
thread_local uint32_t aaStateN = 0;
int64_t clock_pair_cost() {  // (one pair of clock reads, measured once: taken out of each timed call)
    static const int64_t cost = [] {
        int64_t best = INT64_MAX;
        for (int i = 0; i < 64; ++i) {
            const int64_t a = ticks();
            best = std::min(best, ticks() - a);
        }
        return best;
    }();
    return cost;
}
struct AaStateClock {
    bool timed = (++aaStateN & 63) == 0;
    int64_t t0 = timed ? ticks() : 0;
    ~AaStateClock() {
        if (!timed) return;
        const int64_t t = std::max<int64_t>(0, ticks() - t0 - clock_pair_cost());
        aaStateCalls.fetch_add(64, std::memory_order_relaxed);
        aaStateTicks.fetch_add(static_cast<uint64_t>(t) * 64, std::memory_order_relaxed);
    }
};
Const1Fn gfxConst1Original;
ConstsFn gfxConstsOriginal;
RootVaFn gfxSrvOriginal;
using TopologyFn = void(STDMETHODCALLTYPE*)(List*, D3D12_PRIMITIVE_TOPOLOGY);
using VbFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
using IbFn = void(STDMETHODCALLTYPE*)(List*, const D3D12_INDEX_BUFFER_VIEW*);
TopologyFn topologyOriginal;
VbFn vbOriginal;
IbFn ibOriginal;
void note_gfx_consts(List* l, UINT index, UINT n, const void* data, UINT offset) {
    if (ownCalls || index >= 64 || offset >= 64 || !data) return;
    const AaStateClock clock;
    ListState& s = state_of(l);
    if (!s.gfxConsts) s.gfxConsts.reset(new uint32_t[64 * 64]());
    n = std::min<UINT>(n, 64 - offset);
    std::memcpy(&s.gfxConsts[index * 64 + offset], data, n * 4);
    for (UINT i = 0; i < n; ++i) s.gfxConstSet[index] |= 1ull << (offset + i);
}
void STDMETHODCALLTYPE gfxConst1Hook(List* l, UINT index, UINT value, UINT offset) {
    note_gfx_consts(l, index, 1, &value, offset);
    gfxConst1Original(l, index, value, offset);
}
void STDMETHODCALLTYPE gfxConstsHook(List* l, UINT index, UINT n, const void* data, UINT offset) {
    note_gfx_consts(l, index, n, data, offset);
    gfxConstsOriginal(l, index, n, data, offset);
}
void STDMETHODCALLTYPE gfxSrvHook(List* l, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!ownCalls && index < 64) {
        const AaStateClock clock;
        state_of(l).gfxSrv[index] = va;
    }
    gfxSrvOriginal(l, index, va);
}
void STDMETHODCALLTYPE topologyHook(List* l, D3D12_PRIMITIVE_TOPOLOGY t) {
    if (!ownCalls) {
        const AaStateClock clock;
        state_of(l).topology = t;
    }
    topologyOriginal(l, t);
}
void STDMETHODCALLTYPE vbHook(List* l, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        for (UINT i = 0; i < n && start + i < 16; ++i) {
            s.vbs[start + i] = v ? v[i] : D3D12_VERTEX_BUFFER_VIEW{};
            if (v)
                s.vbMask |= 1u << (start + i);
            else
                s.vbMask &= ~(1u << (start + i));
        }
    }
    vbOriginal(l, start, n, v);
}
using BlendFn = void(STDMETHODCALLTYPE*)(List*, const FLOAT[4]);
using StencilFn = void(STDMETHODCALLTYPE*)(List*, UINT);
using PredicationFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT64, D3D12_PREDICATION_OP);
using ViewMaskFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList1*, UINT);
using ShadingRateFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList5*, D3D12_SHADING_RATE,
                                               const D3D12_SHADING_RATE_COMBINER*);
using ShadingImageFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList5*, ID3D12Resource*);
BlendFn blendOriginal;
StencilFn stencilOriginal;
PredicationFn predicationOriginal;
ViewMaskFn viewMaskOriginal;
ShadingRateFn shadingRateOriginal;
ShadingImageFn shadingImageOriginal;
void STDMETHODCALLTYPE blendHook(List* l, const FLOAT f[4]) {
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        for (int i = 0; i < 4; ++i) s.blend[i] = f ? f[i] : 1.0f;
    }
    blendOriginal(l, f);
}
void STDMETHODCALLTYPE stencilHook(List* l, UINT ref) {
    if (!ownCalls) {
        const AaStateClock clock;
        state_of(l).stencilRef = ref;
    }
    stencilOriginal(l, ref);
}
void STDMETHODCALLTYPE predicationHook(List* l, ID3D12Resource* buffer, UINT64 offset, D3D12_PREDICATION_OP op) {
    if (!ownCalls) {
        const AaStateClock clock;
        state_of(l).predicated = buffer != nullptr;
    }
    predicationOriginal(l, buffer, offset, op);
}
void STDMETHODCALLTYPE viewMaskHook(ID3D12GraphicsCommandList1* l, UINT mask) {
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        s.viewMask = mask;
        s.viewMaskSet = true;
    }
    viewMaskOriginal(l, mask);
}
void STDMETHODCALLTYPE shadingRateHook(ID3D12GraphicsCommandList5* l, D3D12_SHADING_RATE rate,
                                       const D3D12_SHADING_RATE_COMBINER* c) {
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        s.shadingRate = rate;
        s.combiners[0] = c ? c[0] : D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
        s.combiners[1] = c ? c[1] : D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
        s.shadingRateSet = true;
    }
    shadingRateOriginal(l, rate, c);
}
using ClearUavFloatFn = void(STDMETHODCALLTYPE*)(List*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                 ID3D12Resource*, const FLOAT[4], UINT, const D3D12_RECT*);
using ClearUavUintFn = void(STDMETHODCALLTYPE*)(List*, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                ID3D12Resource*, const UINT[4], UINT, const D3D12_RECT*);
ClearUavFloatFn clearUavFloatOriginal;
ClearUavUintFn clearUavUintOriginal;
void STDMETHODCALLTYPE clearUavFloatHook(List* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                         ID3D12Resource* r, const FLOAT v[4], UINT n, const D3D12_RECT* rects) {
    if (!ownCalls && r) {
        const AaStateClock clock;
        note_any_write(state_of(l), r);
        cull_clear(state_of(l), r, "a UAV clear (ClearUnorderedAccessViewFloat)");
        if (mask_writers_on()) mask_writer_seen(l, state_of(l), r, "a UAV clear", nullptr, false);
    }
    clearUavFloatOriginal(l, g, c, r, v, n, rects);
}
void STDMETHODCALLTYPE clearUavUintHook(List* l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                        ID3D12Resource* r, const UINT v[4], UINT n, const D3D12_RECT* rects) {
    if (!ownCalls && r) {
        const AaStateClock clock;
        note_any_write(state_of(l), r);
        cull_clear(state_of(l), r, "a UAV clear (ClearUnorderedAccessViewUint)");
        if (mask_writers_on()) mask_writer_seen(l, state_of(l), r, "a UAV clear", nullptr, false);
    }
    clearUavUintOriginal(l, g, c, r, v, n, rects);
}
void STDMETHODCALLTYPE shadingImageHook(ID3D12GraphicsCommandList5* l, ID3D12Resource* image) {
    if (!ownCalls) {
        const AaStateClock clock;
        state_of(l).shadingRateImage = image != nullptr;
    }
    shadingImageOriginal(l, image);
}
// The graphics state the deferred redraw needs, hooked as one set: at instance creation with focus_aa's triggers,
// or by the tests around their checks (aa_state_hooks(false) puts every slot back: the shipping set without them).
void** aaListVtable = nullptr;
void** aaList1Vtable = nullptr;
void** aaList2Vtable = nullptr;
void** aaList5Vtable = nullptr;
bool aaStateHooked = false;
// (focus culling) an immediate write into a followed buffer: ours can't follow it
using WriteImmediateFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList2*, UINT,
                                                  const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER*,
                                                  const D3D12_WRITEBUFFERIMMEDIATE_MODE*);
WriteImmediateFn writeImmediateOriginal;
void STDMETHODCALLTYPE writeImmediateHook(ID3D12GraphicsCommandList2* l, UINT n,
                                          const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* p,
                                          const D3D12_WRITEBUFFERIMMEDIATE_MODE* m) {
    if (!ownCalls && p) {
        ListState& s = state_of(l);
        for (UINT i = 0; i < n; ++i) cull_immediate(s, p[i].Dest);
    }
    writeImmediateOriginal(l, n, p, m);
}
void STDMETHODCALLTYPE ibHook(List* l, const D3D12_INDEX_BUFFER_VIEW* v);
bool aa_state_hooks(bool on) {
    if (on == aaStateHooked || !aaListVtable) return on == aaStateHooked;
    void* dummy = nullptr;
    const auto set = [&](void** vt, size_t slot, void* hook, void** original) {
        if (!vt) return true;
        return on ? vtable_patch(vt, slot, hook, original) : vtable_patch(vt, slot, *original, &dummy);
    };
    bool ok = set(aaListVtable, simqvfr_slot_SetGraphicsRootConstantBufferView(), reinterpret_cast<void*>(&gfxCbvHook),
                  reinterpret_cast<void**>(&gfxCbvOriginal)) &&
              set(aaListVtable, simqvfr_slot_SetDescriptorHeaps(), reinterpret_cast<void*>(&heapsHook),
                  reinterpret_cast<void**>(&heapsOriginal)) &&
              set(aaListVtable, simqvfr_slot_SetGraphicsRoot32BitConstant(), reinterpret_cast<void*>(&gfxConst1Hook),
                  reinterpret_cast<void**>(&gfxConst1Original)) &&
              set(aaListVtable, simqvfr_slot_SetGraphicsRoot32BitConstants(), reinterpret_cast<void*>(&gfxConstsHook),
                  reinterpret_cast<void**>(&gfxConstsOriginal)) &&
              set(aaListVtable, simqvfr_slot_SetGraphicsRootShaderResourceView(), reinterpret_cast<void*>(&gfxSrvHook),
                  reinterpret_cast<void**>(&gfxSrvOriginal)) &&
              set(aaListVtable, simqvfr_slot_IASetPrimitiveTopology(), reinterpret_cast<void*>(&topologyHook),
                  reinterpret_cast<void**>(&topologyOriginal)) &&
              set(aaListVtable, simqvfr_slot_IASetVertexBuffers(), reinterpret_cast<void*>(&vbHook),
                  reinterpret_cast<void**>(&vbOriginal)) &&
              set(aaListVtable, simqvfr_slot_IASetIndexBuffer(), reinterpret_cast<void*>(&ibHook),
                  reinterpret_cast<void**>(&ibOriginal)) &&
              set(aaListVtable, simqvfr_slot_OMSetBlendFactor(), reinterpret_cast<void*>(&blendHook),
                  reinterpret_cast<void**>(&blendOriginal)) &&
              set(aaListVtable, simqvfr_slot_OMSetStencilRef(), reinterpret_cast<void*>(&stencilHook),
                  reinterpret_cast<void**>(&stencilOriginal)) &&
              set(aaListVtable, simqvfr_slot_SetPredication(), reinterpret_cast<void*>(&predicationHook),
                  reinterpret_cast<void**>(&predicationOriginal)) &&
              set(aaListVtable, simqvfr_slot_ClearUnorderedAccessViewFloat(),
                  reinterpret_cast<void*>(&clearUavFloatHook), reinterpret_cast<void**>(&clearUavFloatOriginal)) &&
              set(aaListVtable, simqvfr_slot_ClearUnorderedAccessViewUint(), reinterpret_cast<void*>(&clearUavUintHook),
                  reinterpret_cast<void**>(&clearUavUintOriginal)) &&
              set(aaList2Vtable, simqvfr_slot_WriteBufferImmediate(), reinterpret_cast<void*>(&writeImmediateHook),
                  reinterpret_cast<void**>(&writeImmediateOriginal)) &&
              set(aaList1Vtable, simqvfr_slot_SetViewInstanceMask(), reinterpret_cast<void*>(&viewMaskHook),
                  reinterpret_cast<void**>(&viewMaskOriginal)) &&
              set(aaList5Vtable, simqvfr_slot_RSSetShadingRate(), reinterpret_cast<void*>(&shadingRateHook),
                  reinterpret_cast<void**>(&shadingRateOriginal)) &&
              set(aaList5Vtable, simqvfr_slot_RSSetShadingRateImage(), reinterpret_cast<void*>(&shadingImageHook),
                  reinterpret_cast<void**>(&shadingImageOriginal));
    if (ok) aaStateHooked = on;
    logf("d3d12 multiview: focus aa: the deferred redraw's state hooks %s%s", on ? "in" : "out",
         ok ? "" : " (a slot refused)");
    return ok;
}
void STDMETHODCALLTYPE ibHook(List* l, const D3D12_INDEX_BUFFER_VIEW* v) {
    if (!ownCalls) {
        const AaStateClock clock;
        ListState& s = state_of(l);
        s.hasIb = v != nullptr;
        s.ib = v ? *v : D3D12_INDEX_BUFFER_VIEW{};
    }
    ibOriginal(l, v);
}
void STDMETHODCALLTYPE gfxTableHook(List* l, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookLists);
    if (!ownCalls && index < 64) state_of(l).gfxTables[index] = h.ptr;
    gfxTableOriginal(l, index, h);
}
void STDMETHODCALLTYPE computeTableHook(List* l, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    HookClock clock(kHookLists);
    if (!ownCalls && index < 64) {
        ListState& s = state_of(l);
        s.computeTables[index] = h.ptr;
        s.computeKind[index] = 1;
    }
    computeTableOriginal(l, index, h);
}
bool copy_slice1(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                 const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box);
void STDMETHODCALLTYPE copyRegionHook(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                      const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    HookClock clock(kHookLists);
    if (!ownCalls) ei_cut(state_of(l), kEiCutWrite);
    if (!ownCalls && dst && dst->pResource && aa_auto()) note_any_write(state_of(l), dst->pResource);
    if (!ownCalls && dst && dst->pResource && mask_writers_on())
        mask_writer_seen(l, state_of(l), dst->pResource, "a copy (CopyTextureRegion)", nullptr, false);
    if (!ownCalls && opts.census && dst && src && dst->pResource && src->pResource) {
        Room rs, rd;
        const bool fromRoom = room_of(src->pResource, &rs), intoRoom = room_of(dst->pResource, &rd);
        if (fromRoom || intoRoom) {
            const D3D12_RESOURCE_DESC dd = real_desc(dst->pResource), sd = real_desc(src->pResource);
            char key[256];
            std::snprintf(key, sizeof(key), "from %s %llux%u fmt %d box %s into %s %llux%u fmt %d at %u,%u (%s)",
                          fromRoom ? "a room texture" : "a texture", static_cast<unsigned long long>(sd.Width),
                          sd.Height, static_cast<int>(sd.Format),
                          box ? (std::to_string(box->left) + "-" + std::to_string(box->right) + " x " +
                                 std::to_string(box->top) + "-" + std::to_string(box->bottom))
                                    .c_str()
                              : "whole",
                          intoRoom ? "a room texture" : "a texture", static_cast<unsigned long long>(dd.Width),
                          dd.Height, static_cast<int>(dd.Format), x, y,
                          src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? "texture to texture"
                                                                                 : "with a buffer footprint");
            AcquireSRWLockExclusive(&copyCensusLock);
            ++copyCensus[key].n;
            ReleaseSRWLockExclusive(&copyCensusLock);
        }
    }
    copyRegionOriginal(l, dst, x, y, z, src, box);
    if (!ownCalls && !passing && dst && src && dst->pResource && src->pResource && !box && !x && !y && !z &&
        dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
        src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && !dst->SubresourceIndex && !src->SubresourceIndex &&
        room_of(src->pResource) && !room_of(dst->pResource))
        final_from_copy(l, dst->pResource, src->pResource, D3D12_RESOURCE_STATE_COPY_SOURCE, "texture copy");
    // Stage 3: a copy out of a room texture into another texture (a per-view input of the upscaler) traces it to the
    // room texture; a copy of a pending hand-back's game output into a room texture takes ours along. focus_aa's own
    // result written into slice 1 now (aaWrote): slice 1 as fresh as slice 0.
    bool aaWrote = false;
    if (!ownCalls && (opts.stages & kStageDlss) && dst && src && dst->pResource && src->pResource &&
        dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
        src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        const bool fromRoom = room_of(src->pResource), intoRoom = room_of(dst->pResource);
        if (fromRoom && !intoRoom) note_lineage(dst->pResource, src->pResource, 2);
        if (!fromRoom && intoRoom)
            hand_back_from(l, &src->pResource, 1, dst->pResource, D3D12_RESOURCE_STATE_COPY_DEST, false);
        aaWrote = aa_note_copy(l, dst, x, src, box, fromRoom, intoRoom);
    }
    // Slice 1's freshness: a copy into a room texture's slice 0 (mip 0) writes slice 1 only when made for it below.
    const bool texToTex = !ownCalls && dst && src && dst->pResource && src->pResource &&
                          dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                          src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const bool intoSlice0 = !ownCalls && dst && dst->pResource &&
                            dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && dst->SubresourceIndex == 0 &&
                            room_of(dst->pResource);
    if (intoSlice0) flush_writes(state_of(l));
    if (texToTex && !src->SubresourceIndex && room_of(src->pResource) && !room_of(dst->pResource))
        note_copied_from(dst->pResource, src->pResource);
    const bool made = copy_slice1(l, dst, x, y, z, src, box) || aaWrote;
    if (intoSlice0)
        note_write(&state_of(l), dst->pResource, made, nullptr,
                   made ? nullptr
                        : (src && src->pResource && room_of(src->pResource)
                               ? "a copy from a room texture not made for slice 1"
                               : "a copy from a texture outside the room (slice 1 not written)"),
                   src && src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? src->pResource : nullptr);
}
// A copy from a room texture's slice 0 into another's (the game's own whole-target copies: scene colour into its
// history or refraction source, depth into its float copy): slice 1 copied the same way, so the focus views follow.
bool copy_slice1(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                 const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) {
    if (ownCalls || !opts.sliceCopies || !dst || !src || dst->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
        src->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        return false;
    Room rs, rd;
    if (!room_of(src->pResource, &rs) || !room_of(dst->pResource, &rd) || src->SubresourceIndex >= rs.mips ||
        dst->SubresourceIndex >= rd.mips || rs.samples != rd.samples)
        return false;
    D3D12_TEXTURE_COPY_LOCATION d1 = *dst, s1 = *src;
    d1.SubresourceIndex = subresource(dst->SubresourceIndex, 1, 0, rd.mips, 2);
    s1.SubresourceIndex = subresource(src->SubresourceIndex, 1, 0, rs.mips, 2);
    if (prof::phase_eyes_only(state_of(l).profPhase)) return false;  // (the GPU profile's P2: slice 1 not kept)
    if (!safe_copy(kSiteSliceCopy, d1, x, y, z, s1, box)) return false;
    const uint64_t timed = prof_begin(l, state_of(l));
    {
        Own own;
        copyRegionOriginal(l, &d1, x, y, z, &s1, box);
    }
    prof::end(l, timed, prof::kSliceCopy);
    bump(kSliceCopies);
    return true;
}
// The game's CBV/SRV/UAV heaps followed (the census, F1b); its main shader-visible heap (65536 descriptors or more) made
// with a tail of ours (F1b stage 1's remade tables live there: a table must be in the heap the list binds), up to the
// device's heap limit. Refused with the tail: made as asked, logged (its passes then stay single).
constexpr UINT kGrowFrom = 65536, kTailLeast = 64;
std::atomic<UINT> tailWanted{4096};  // (the tests: a game's heap near the device's limit)
constexpr UINT kPostKeep = 448;      // the post stage's share of a tail before focus screen masks take any
UINT heap_limit(ID3D12Device* d) {
    UINT most = 1000000;  // (resource binding tiers 1 and 2; tier 3 may say more)
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 o19{};
    if (SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &o19, sizeof(o19))) &&
        o19.MaxViewDescriptorHeapSize > most)
        most = o19.MaxViewDescriptorHeapSize;
    return most;
}
// F1b (post): a resolve of a multisampled room texture into another room texture (the game's MSAA resolve of its scene
// colour before its post) resolves slice 1 too, so the post made on slice 1 reads the focus views resolved.
using ResolveFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT);
ResolveFn resolveOriginal;
void STDMETHODCALLTYPE resolveHook(List* l, ID3D12Resource* dst, UINT dstSub, ID3D12Resource* src, UINT srcSub,
                                   DXGI_FORMAT format) {
    if (ownCalls || passing) return resolveOriginal(l, dst, dstSub, src, srcSub, format);
    if (aa_auto()) note_any_write(state_of(l), dst);
    if (mask_writers_on()) mask_writer_seen(l, state_of(l), dst, "a resolve (ResolveSubresource)", nullptr, false);
    {
        Passing p;  // (a wrapping layer's own hook below ours passes it through)
        resolveOriginal(l, dst, dstSub, src, srcSub, format);
    }
    Room rd{}, rs{};
    if (srcSub == 0 && dstSub == 0 && !room_of(dst) && room_of(src))  // (into a submitted image: the final pass)
        return final_from_copy(l, dst, src, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, "resolve");
    // Slice 1's freshness: a resolve into a room texture's slice 0 writes slice 1 only when made for it below.
    const bool intoSlice0 = dstSub == 0 && room_of(dst);
    if (intoSlice0) flush_writes(state_of(l));
    auto single = [&](const char* why) {
        if (intoSlice0) note_write(&state_of(l), dst, false, nullptr, why, src);
    };
    if (!(opts.stages & kStagePost) || !is_active() || !room_of(dst, &rd) || !room_of(src, &rs) || dstSub >= rd.mips ||
        srcSub >= rs.mips)
        return single("a resolve from a texture outside the room (slice 1 not written)");
    if (prof::phase_eyes_only(state_of(l).profPhase)) return single("the GPU profile's P2 (slice 1 not kept)");
    const UINT dst1 = subresource(dstSub, 1, 0, rd.mips, 2), src1 = subresource(srcSub, 1, 0, rs.mips, 2);
    if (!safe_resolve(kSiteSliceResolve, dst, dst1, src, src1, format))
        return single("a resolve from a room texture not made for slice 1 (refused by the validation)");
    const uint64_t timed = prof_begin(l, state_of(l));
    {
        Own own;
        resolveOriginal(l, dst, dst1, src, src1, format);
    }
    prof::end(l, timed, prof::kSliceCopy);
    bump(kSliceResolves);
    if (intoSlice0)
        note_write(&state_of(l), dst, true, nullptr, nullptr, src);  // (its edge: the scene colour's lineage)
    if (say(kSayResolve, 2))
        logf(
            "d3d12 multiview: post: a resolve of room texture %p into room texture %p (%u samples, fmt %d) made for "
            "slice 1 too",
            static_cast<void*>(src), static_cast<void*>(dst), rs.samples, static_cast<int>(format));
}

// GetDesc on a heap grown with our tail: the game's NumDescriptors to every caller but the runtime (the vtable copy, as
// a room texture's GetDesc).
using HeapGetDescFn = D3D12_DESCRIPTOR_HEAP_DESC*(STDMETHODCALLTYPE*)(ID3D12DescriptorHeap*,
                                                                      D3D12_DESCRIPTOR_HEAP_DESC*);
struct HeapClass {
    ObjectVtable vtable;
    HeapGetDescFn getDesc = nullptr;
};
HeapClass heapClasses[4];
SRWLOCK grownLock = SRWLOCK_INIT;
std::unordered_map<ID3D12DescriptorHeap*, UINT> grownHeaps;  // a grown heap -> our tail's slots
D3D12_DESCRIPTOR_HEAP_DESC* STDMETHODCALLTYPE heapGetDescHook(ID3D12DescriptorHeap* self,
                                                              D3D12_DESCRIPTOR_HEAP_DESC* out) {
    void* const* vt = *reinterpret_cast<void* const* const*>(self);
    const HeapClass* c = nullptr;
    for (const HeapClass& h : heapClasses)
        if (h.vtable.copy() == vt) c = &h;
    if (!c || !c->getDesc) {  // (never: the hook is only in the copies it was installed in)
        std::memset(out, 0, sizeof(*out));
        return out;
    }
    D3D12_DESCRIPTOR_HEAP_DESC* r = c->getDesc(self, out);
    if (!r) return r;
    AcquireSRWLockShared(&grownLock);
    const auto it = grownHeaps.find(self);
    const UINT tail = it != grownHeaps.end() ? it->second : 0;
    ReleaseSRWLockShared(&grownLock);
    if (tail && r->NumDescriptors > tail && !runtime_module(_ReturnAddress(), false)) r->NumDescriptors -= tail;
    return r;
}
void report_game_size(ID3D12DescriptorHeap* heap, UINT tail) {
    AcquireSRWLockExclusive(&grownLock);
    grownHeaps[heap] = tail;
    ReleaseSRWLockExclusive(&grownLock);
    AcquireSRWLockExclusive(&descLock);
    bool done = false;
    for (HeapClass& c : heapClasses)
        if (c.vtable.own() && c.vtable.adopt(heap)) {
            done = true;
            break;
        }
    if (!done)
        for (HeapClass& c : heapClasses) {
            if (c.vtable.own()) continue;
            void* original = nullptr;
            done =
                c.vtable.install(heap, simqvfr_slot_HeapSlots(),
                                 {{simqvfr_slot_HeapGetDesc(), reinterpret_cast<void*>(&heapGetDescHook), &original}});
            if (done) c.getDesc = reinterpret_cast<HeapGetDescFn>(original);
            break;
        }
    ReleaseSRWLockExclusive(&descLock);
    logf("d3d12 multiview: post: the grown heap %p %s", static_cast<void*>(heap),
         done ? "answers GetDesc with the game's size (the runtime sees ours)"
              : "can't have its GetDesc narrowed (its vtable unreadable): it answers its size with our tail");
}
void forget_grown(ID3D12DescriptorHeap* heap) {
    AcquireSRWLockExclusive(&grownLock);
    grownHeaps.erase(heap);
    ReleaseSRWLockExclusive(&grownLock);
}

void masks_new_heap(ID3D12Device* d, const HeapRec& h);  // (focus screen masks: below)
thread_local int inHeapHook = 0;  // a wrapping layer's own CreateDescriptorHeap below ours: passed through
HRESULT STDMETHODCALLTYPE heapHook(ID3D12Device* d, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid, void** out) {
    if (inHeapHook) return heapOriginal(d, desc, riid, out);
    struct In {
        In() { ++inHeapHook; }
        ~In() { --inHeapHook; }
    } in;
    const bool follow = recording.load(std::memory_order_relaxed) && !ownCalls && desc &&
                        desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && riid == __uuidof(ID3D12DescriptorHeap);
    const bool visible = desc && (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE);
    UINT tail = 0;
    HRESULT hr = E_FAIL;
    if (follow && visible && (opts.stages & kStagePost) && desc->NumDescriptors >= kGrowFrom && !opts.heapTail)
        logf(
            "d3d12 multiview: post: the game's shader-visible heap of %u descriptors made as asked (no tail of ours: "
            "ace_multiview_heap_tail=0): its passes stay single",
            desc->NumDescriptors);
    if (follow && visible && (opts.stages & kStagePost) && desc->NumDescriptors >= kGrowFrom && opts.heapTail) {
        const UINT most = heap_limit(d);
        const UINT wanted = tailWanted.load(std::memory_order_relaxed);
        tail = most > desc->NumDescriptors ? std::min(wanted, most - desc->NumDescriptors) : 0;
        if (tail >= kTailLeast &&
            !vram_room_for(d, uint64_t{tail} * d->GetDescriptorHandleIncrementSize(desc->Type), kVramTail)) {
            tail = 0;  // (logged by the guard)
        } else if (tail >= kTailLeast) {
            D3D12_DESCRIPTOR_HEAP_DESC grown = *desc;
            grown.NumDescriptors += tail;
            hr = heapOriginal(d, &grown, riid, out);
            logf("d3d12 multiview: post: the game's shader-visible heap of %u descriptors %s (the device's limit %u)%s",
                 desc->NumDescriptors,
                 SUCCEEDED(hr) ? ("made with " + std::to_string(tail) + " more of ours at its end").c_str()
                               : "refused with our tail: made as asked, its passes stay single",
                 most,
                 SUCCEEDED(hr) && tail < wanted
                     ? (": a tail of " + std::to_string(tail) + " (we'd want " + std::to_string(wanted) +
                        "); the passes doubled in the frames in flight share it, the rest kept single (the per-second "
                        "post line counts them)")
                           .c_str()
                     : "");
        } else {
            logf(
                "d3d12 multiview: post: the game's shader-visible heap of %u descriptors leaves %u under the device's "
                "limit %u (we need %u): made as asked, its passes stay single",
                desc->NumDescriptors, tail, most, kTailLeast);
        }
        if (FAILED(hr)) tail = 0;
    }
    if (!tail) hr = heapOriginal(d, desc, riid, out);
    if (FAILED(hr) || !follow || !out || !*out) return hr;
    auto* heap = static_cast<ID3D12DescriptorHeap*>(*out);
    auto rec = std::make_shared<HeapRec>();
    rec->heap = heap;
    rec->cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    rec->gpu = visible ? heap->GetGPUDescriptorHandleForHeapStart().ptr : 0;
    rec->count = desc->NumDescriptors;
    rec->step = d->GetDescriptorHandleIncrementSize(desc->Type);
    rec->visible = visible;
    rec->tail = tail;
    // Focus screen masks: the tail is the post stage's first (its remade tables, a ring); our tables (kFrames x 8) only
    // from what is left past kPostKeep slots for it, never from its share.
    constexpr UINT kMaskReserve = kFrames * dxil::kMaskSlots;
    if (tail && opts.screenMasks && tail >= kPostKeep + kMaskReserve)
        rec->maskAt = desc->NumDescriptors + tail - kMaskReserve;
    if (tail && opts.screenMasks)
        logf("d3d12 multiview: screen masks: heap of %u descriptors, a tail of %u: %s", desc->NumDescriptors, tail,
             rec->maskAt != UINT32_MAX ? ("our tables in its last " + std::to_string(kMaskReserve) + " slots, " +
                                          std::to_string(tail - kMaskReserve) + " left to the post stage")
                                             .c_str()
                                       : ("too small for our tables beside the post stage's " +
                                          std::to_string(kPostKeep) + ": its draws' focus views read the eye masks")
                                             .c_str());
    rec->generation = heapGeneration.fetch_add(1) + 1;
    rec->ids.reset(new std::atomic<uint32_t>[rec->count]());
    if (visible) rec->origin.reset(new std::atomic<SIZE_T>[rec->count]());
    uint32_t ringN = rec->maskAt != UINT32_MAX ? rec->maskAt - desc->NumDescriptors : tail;
    // (focus culling: fixed slots for its views, written once each, so its dispatches never wait on the ring)
    constexpr uint32_t kCullFixed = 32;
    if (tail && focusCullMode.load(std::memory_order_relaxed) && ringN >= kTailLeast + kCullFixed) {
        ringN -= kCullFixed;
        rec->cullAt = desc->NumDescriptors + ringN;
        rec->cullN = kCullFixed;
        logf(
            "d3d12 multiview: focus cull: heap of %u descriptors: %u fixed slots for our views at %u (%u left to the "
            "ring)",
            desc->NumDescriptors, kCullFixed, rec->cullAt, ringN);
    }
    if (tail) rec->ring.reset(ringN);
    if (rec->maskAt != UINT32_MAX) masks_new_heap(d, *rec);  // (every table slot written before any list binds it)
    viewStep.store(rec->step, std::memory_order_relaxed);
    forget_heap(heap, 0);  // (one made at an address a released heap had)
    AcquireSRWLockExclusive(&descRecordLock);
    recHeaps.insert(std::upper_bound(recHeaps.begin(), recHeaps.end(), rec->cpu,
                                     [](SIZE_T v, const std::shared_ptr<HeapRec>& h) { return v < h->cpu; }),
                    rec);
    ReleaseSRWLockExclusive(&descRecordLock);
    attach_sentinel(heap, kKindHeap, rec->generation);
    if (tail && opts.heapGetDesc) {
        report_game_size(heap, tail);
    } else if (tail) {
        logf(
            "d3d12 multiview: post: the grown heap %p keeps its vtable (ace_multiview_heap_getdesc=0): it answers "
            "GetDesc with our tail counted (%u more)",
            static_cast<void*>(heap), tail);
    }
    if (visible && opts.census)
        logf("d3d12 multiview: table census: a shader-visible heap of %u descriptors followed", desc->NumDescriptors);
    return hr;
}

}  // namespace
void census_sample_now(double budgetMs, bool forget) {
    censusBudgetMs = budgetMs;
    censusTicks.store(0);
    censusSpent.store(false);
    censusScanned.store(0);
    censusSkipped.store(0);
    censusRepeats.store(0);
    if (forget) {
        AcquireSRWLockExclusive(&censusSeenLock);
        censusSeen.clear();
        ReleaseSRWLockExclusive(&censusSeenLock);
    }
    censusSample.fetch_add(1);
    censusFrame.store(frames.load());
}
CensusCost census_cost() {
    return {ms(censusTicks.load()), censusScanned.load(), censusSkipped.load(), censusRepeats.load(),
            censusSpent.load()};
}
bool pass_census_of(ID3D12PipelineState* pso, PassCensusRow& out) {
    AcquireSRWLockShared(&passCensusLock);
    const auto it = passCensus.find(pso);
    const bool found = it != passCensus.end();
    if (found)
        out = {it->second.draws, it->second.dispatches, it->second.roomSrv, it->second.roomUav, it->second.otherUav};
    ReleaseSRWLockShared(&passCensusLock);
    return found;
}
size_t copy_census_rows() {
    AcquireSRWLockShared(&copyCensusLock);
    const size_t n = copyCensus.size();
    ReleaseSRWLockShared(&copyCensusLock);
    return n;
}
namespace {

void copy_census_log() {
    std::vector<std::pair<std::string, CopyEntry>> rows;
    AcquireSRWLockExclusive(&copyCensusLock);
    rows.assign(copyCensus.begin(), copyCensus.end());
    copyCensus.clear();
    ReleaseSRWLockExclusive(&copyCensusLock);
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.n > b.second.n; });
    for (size_t i = 0; i < rows.size() && i < 16; ++i)
        logf("d3d12 multiview: copy census: %llu copy(ies) %s", static_cast<unsigned long long>(rows[i].second.n),
             rows[i].first.c_str());
}

// The twin for this draw, or null: when it may be bound (a session, not failed safe, our CBV bound for this root
// signature, the twin ready). The twins draw the eyes too, so a depth prepass and its main pass must come from one
// pipeline set (F1a's first run lost the steering wheel and driver with twins and the game's pipelines mixed): a list
// doubles every stereo draw or none (DoublingMode, before_draw).
ID3D12PipelineState* focus_twin(ListState& s, int& kind) {
    ID3D12PipelineState* twin = nullptr;
    kind = s.gamePso ? twin_of(s.gamePso, twin) : 0;
    if (kind == 2 && s.rootIndex != UINT32_MAX && is_active()) return twin;
    if (kind == 1 && s.stereo && s.roomTargets) bump(kStereoDrawsNoTwin);
    return nullptr;
}

bool geometry_now(Geometry& g) {
    if (!geometryKnown.load(std::memory_order_acquire)) return false;
    AcquireSRWLockShared(&geometryLock);
    g = geometry;
    ReleaseSRWLockShared(&geometryLock);
    return g.focusW && g.focusH;
}

void set_four(List* l, ListState& s) {
    Geometry g;
    if (!geometry_now(g)) return;
    D3D12_VIEWPORT four[4];
    D3D12_RECT rects[4];
    four_views(g, s.eyes, four, rects, s.eyeRectsSet ? s.eyeRects : nullptr);
    viewportsOriginal(l, 4, four);
    scissorsOriginal(l, 4, rects);
}

void STDMETHODCALLTYPE viewportsHook(List* l, UINT n, const D3D12_VIEWPORT* v) {
    HookClock clock(kHookLists);
    if (ownCalls) return viewportsOriginal(l, n, v);
    ListState& s = state_of(l);
    s.stereo = is_active() && opts.bind && opts.rooms && geometryKnown.load(std::memory_order_acquire) &&
               stereo_viewports(n, v);
    s.vpCount = n;
    if (n && v) s.vp0 = v[0];
    s.vpN = v ? std::min<UINT>(n, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) : 0;
    if (s.vpN) std::memcpy(s.vps, v, s.vpN * sizeof(*v));
    if (!s.stereo) return viewportsOriginal(l, n, v);
    s.eyes[0] = v[0];
    s.eyes[1] = v[1];
    bump(kStereoPasses);
    set_four(l, s);
}

void STDMETHODCALLTYPE scissorsHook(List* l, UINT n, const D3D12_RECT* r) {
    HookClock clock(kHookLists);
    if (ownCalls) return scissorsOriginal(l, n, r);
    ListState& s = state_of(l);
    s.scN = r ? std::min<UINT>(n, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) : 0;
    if (s.scN) std::memcpy(s.scs, r, s.scN * sizeof(*r));
    if (n == 2 && r) {
        s.eyeRects[0] = r[0];
        s.eyeRects[1] = r[1];
        s.eyeRectsSet = true;
        if (s.stereo) return set_four(l, s);
    } else {
        s.eyeRectsSet = false;
    }
    scissorsOriginal(l, n, r);
}

void finish_pass(List* l, ListState& s);  // (the debug compose, below)

void STDMETHODCALLTYPE omHook(List* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                              const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    HookClock clock(kHookLists);
    if (ownCalls) return omOriginal(l, n, rts, single, ds);
    ListState& s = state_of(l);
    finish_pass(l, s);
    flush_writes(s);
    s.targetRoomsN = 0;
    s.targetsSingle = false;
    s.roomTargets = false;
    s.debugTarget = nullptr;
    s.passFocusDraws = 0;
    s.rtN = 0;
    s.dsBound = s.dsRoom = false;
    s.dsRoomResource = nullptr;
    s.dsReadOnly = false;
    s.rtFirst = nullptr;
    s.finalTarget = {};
    s.plainTargetsN = 0;
    s.maskRt = {};
    s.plainRt = {};
    s.maskWriteRt = nullptr;
    if (mask_writers_on() && (!n || rts) && n <= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        for (UINT i = 0; i < n && !s.maskWriteRt; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i];
            if (single) h.ptr += static_cast<SIZE_T>(i) * rtvStep;
            if (ID3D12Resource* t = mask_writer_view(h); mask_writer_slot(t) >= 0) s.maskWriteRt = t;
        }
        if (ds && !s.maskWriteRt)
            if (ID3D12Resource* t = mask_writer_view(*ds); mask_writer_slot(t) >= 0) s.maskWriteRt = t;
    }
    if (!opts.postChain && n == 1 && rts && !ds && any_rtv(rts[0], s.plainRt)) s.plainRtv = rts[0];
    if (opts.screenMasks && n == 1 && rts && mask_rtv(rts[0], s.maskRt)) {
        s.maskRtv = rts[0];
        s.maskRtDepth = ds != nullptr;
    }
    if (aa_auto() && (!n || rts) && n <= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        for (UINT i = 0; i < n; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i];
            if (single) h.ptr += static_cast<SIZE_T>(i) * rtvStep;
            if (ID3D12Resource* t = aa_target_of(h)) s.plainTargets[s.plainTargetsN++] = t;
        }
        if (ds)
            if (ID3D12Resource* t = aa_target_of(*ds)) s.plainTargets[s.plainTargetsN++] = t;
    }
    s.otherRts = static_cast<uint8_t>(std::min<UINT>(n, 8) + (ds ? 1 : 0));  // (until the views are looked at)
    s.roomRts = 0;
    s.roomDepth = false;
    if (!is_active() || !opts.bind || n > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT || (!n && !ds) || (n && !rts))
        return omOriginal(l, n, rts, single, ds);
    D3D12_CPU_DESCRIPTOR_HANDLE ours[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
    D3D12_CPU_DESCRIPTOR_HANDLE seconds[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    int room = 0, other = 0;
    ID3D12Resource* first = nullptr;  // the debug compose's candidate: the bound room target most like a lit colour
    int bestRank = 0;
    ID3D12Resource* anyRoom = nullptr;  // (the post's output when no room target is colour-like)
    for (UINT i = 0; i < n; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = single ? rts[0] : rts[i];
        if (single) h.ptr += static_cast<SIZE_T>(i) * rtvStep;
        View v;
        if (view_of(h, v) && !v.depth) {
            ours[i] = v.both;
            seconds[i] = v.second;
            s.targetRooms[s.targetRoomsN++] = v.resource;
            if (!anyRoom) anyRoom = v.resource;
            Room bound;
            if (room_of(v.resource, &bound) && colour_rank(bound.format) > bestRank) {
                bestRank = colour_rank(bound.format);
                first = v.resource;
            }
            ++room;
        } else {
            ours[i] = h;
            ++other;
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE oursDepth{}, secondDepth{};
    bool depthRoom = false;
    if (ds) {
        View v;
        if (view_of(*ds, v) && v.depth) {
            oursDepth = v.both;
            secondDepth = v.second;
            s.dsRoomResource = v.resource;
            lastDepthRoom.store(v.resource, std::memory_order_relaxed);  // (the AO diagnostics name it)
            s.dsReadOnly = v.readOnlyDepth;
            s.targetRooms[s.targetRoomsN++] = v.resource;
            depthRoom = true;
            ++room;
        } else {
            ++other;
        }
    }
    {
        Room bound{};
        s.roomFormat = first && room_of(first, &bound) ? bound.format : DXGI_FORMAT_UNKNOWN;
        s.roomRts = static_cast<uint8_t>(room - (depthRoom ? 1 : 0));
        s.roomDepth = depthRoom;
        s.otherRts = static_cast<uint8_t>(other);
    }
    if (!room && n == 1 && !ds && (opts.stages & kStagePost) && plain_rtv(rts[0], s.finalTarget))
        s.finalRtv = rts[0];  // (a final pass's candidate: one plain display-format target)
    if (!room) return omOriginal(l, n, rts, single, ds);
    if (other) {  // all or none: render targets of one array size (D3D12 takes the array index for all of them)
        s.targetsSingle = true;
        if (say(kSayMixed, 8))
            logf("d3d12 multiview: a pass binds %d room target(s) and %d other(s): left as bound, no focus views in it",
                 room, other);
        return omOriginal(l, n, rts, single, ds);
    }
    s.roomTargets = true;
    s.debugTarget = first;
    s.debugState = D3D12_RESOURCE_STATE_RENDER_TARGET;  // (bound as a render target: D3D12 asks it to be in that state)
    s.rtN = n;
    std::memcpy(s.rtBoth, ours, n * sizeof(ours[0]));
    std::memcpy(s.rtSecond, seconds, n * sizeof(seconds[0]));
    s.dsBound = ds != nullptr;
    s.dsRoom = depthRoom;
    s.dsBoth = ds ? (depthRoom ? oursDepth : *ds) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    s.dsSecond = secondDepth;
    s.rtFirst = first ? first : anyRoom;
    omOriginal(l, n, ours, FALSE, ds ? (depthRoom ? &oursDepth : ds) : nullptr);
}

void STDMETHODCALLTYPE clearRtvHook(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT c[4], UINT n,
                                    const D3D12_RECT* r) {
    HookClock clock(kHookLists);
    clearRtvOriginal(l, h, c, n, r);
    if (!ownCalls && aa_auto())
        if (ID3D12Resource* t = aa_target_of(h)) note_any_write(state_of(l), t);
    if (!ownCalls && mask_writers_on())
        mask_writer_seen(l, state_of(l), mask_writer_view(h), "a render target clear", nullptr, false);
    View v;
    if (!ownCalls && is_active() && view_of(h, v) && !v.depth) {
        if (prof::phase_eyes_only(state_of(l).profPhase)) {  // (the GPU profile's P2: slice 1 not kept)
            flush_writes(state_of(l));
            return note_write(&state_of(l), v.resource, false, nullptr, "the GPU profile's P2 (slice 1 not cleared)");
        }
        clearRtvOriginal(l, v.second, c, 0, nullptr);
        bump(kSliceClears);
        flush_writes(state_of(l));
        note_write(&state_of(l), v.resource, true);
    }
}
void STDMETHODCALLTYPE clearDsvHook(List* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT depth,
                                    UINT8 stencil, UINT n, const D3D12_RECT* r) {
    HookClock clock(kHookLists);
    clearDsvOriginal(l, h, f, depth, stencil, n, r);
    if (!ownCalls && aa_auto())
        if (ID3D12Resource* t = aa_target_of(h)) note_any_write(state_of(l), t);
    View v;
    if (!ownCalls && is_active() && view_of(h, v) && v.depth) {
        if (prof::phase_eyes_only(state_of(l).profPhase)) {  // (the GPU profile's P2: slice 1 not kept)
            flush_writes(state_of(l));
            return note_write(&state_of(l), v.resource, false, nullptr, "the GPU profile's P2 (slice 1 not cleared)");
        }
        clearDsvOriginal(l, v.second, f, depth, stencil, 0, nullptr);
        bump(kSliceClears);
        flush_writes(state_of(l));
        note_write(&state_of(l), v.resource, true);
    }
}

// A stereo draw into the room targets that couldn't be doubled: a blocker (no doubling from the next frame until the
// frames are clean again); in a doubling list it is drawn by the game's pipeline among twin-drawn eyes (mixed).
// Counted by cause (BlockCause) for the per-second doubling line; its line said up to kMixedSaidEach times per reason
// (`key`: the cause, or an ExecuteIndirect's own reason), so a later reason is never hidden by an earlier one's lines.
void not_doubled(const ListState& s, BlockCause cause, const char* why, bool counted = false, int key = -1) {
    if (!counted) stereoRoomDraws.fetch_add(1, std::memory_order_relaxed);
    blockers.fetch_add(1, std::memory_order_relaxed);
    blockedBy[cause].fetch_add(1, std::memory_order_relaxed);
    if (!s.doubling) return;
    mixedDraws.fetch_add(1, std::memory_order_relaxed);
    if (mixedSaid[key < 0 ? cause : key].fetch_add(1, std::memory_order_relaxed) < kMixedSaidEach)
        logf(
            "d3d12 multiview: doubling: a stereo draw in a doubling list drawn by the game's pipeline (%s): this "
            "frame's eyes mix the two pipeline sets (its focus image held); doubling off from the next frame",
            why);
}
// A stereo pipeline drawn into the room targets whose twin was refused: doubling off for the session (said once).
void refused_drawn(ID3D12PipelineState* pso, PipeKind k) {
    if (refusedDrawn.load()) return;
    std::string why = k == kPipeRootRefused ? "its root signature has no parameter of ours, or no twin could be queued"
                                            : refused_why(pso);
    char head[64];
    std::snprintf(head, sizeof(head), "pipeline %p's twin refused: ", static_cast<void*>(pso));
    {
        std::lock_guard<std::mutex> lock(refusedLock);
        refusedWhy = head + (why.empty() ? std::string("?") : why);
    }
    refusedDrawn.store(true);
}

// Before a draw: the twin when the draw can be doubled (a stereo pass whose bound targets are all rooms, the second
// draw on, its twin ready; in a doubling list a twin still pending is made or waited for now), else null. The caller
// doubles it only in a doubling list. `indirect`: an ExecuteIndirect (its draw counted by the caller, after its plan).
void proj_capture(List* l, ListState& s);
ID3D12PipelineState* before_draw(List* l, ListState& s, uint32_t instances, bool indirect = false) {
    if (ownCalls) return nullptr;
    if (s.maskWriteRt) mask_writer_seen(l, s, s.maskWriteRt, "a draw into it", s.gamePso, false);
    if (s.stereo && aa_auto()) proj_capture(l, s);
    if (!s.stereo) {
        if (s.roomTargets) {
            bump(kPerEyeDraws);
        }
        if (opts.census && census_sampling() && !census_repeat(s.gamePso, s.gfxRoot)) {  // (lookups in the budget)
            const int64_t t0 = ticks();
            if (census_take(s.gamePso, s.gfxRoot)) {
                if (s.roomTargets) note_room_draw(s, instances);
                census_draw(s);
                censusScanned.fetch_add(1, std::memory_order_relaxed);
            }
            census_spend(t0);
        } else if (opts.census && censusSpent.load(std::memory_order_relaxed) &&
                   censusFrame.load(std::memory_order_relaxed) == frames.load(std::memory_order_relaxed)) {
            censusSkipped.fetch_add(1, std::memory_order_relaxed);
        }
        return nullptr;
    }
    int kind = 0;
    ID3D12PipelineState* twin = focus_twin(s, kind);
    const PipeKind pk = s.gamePso ? kind_of(s.gamePso) : kPipeNeverSeen;
    if (pk == kPipeNotStereo) {  // (one view, e.g. ACE's tyres: the game's pipeline in either mode)
        note_no_twin(s.gamePso, pk, instances);
        return nullptr;
    }
    if (!s.roomTargets) {
        if (!twin) note_no_twin(s.gamePso, pk, instances);
        if (s.targetsSingle) {  // (a room bound beside other targets: drawn as bound, never doubled)
            leftAlone[static_cast<int>(DoubleVerdict::kTargetsNotRooms)].fetch_add(1, std::memory_order_relaxed);
            not_doubled(s, kBlockTargets, "a pass binding room and other targets");
        }
        return nullptr;
    }
    if (!twin && s.doubling && pk == kPipeTwin && s.rootIndex != UINT32_MAX && is_active()) twin = twin_now(s.gamePso);
    if (!twin) {
        note_no_twin(s.gamePso, pk, instances);
        if (pk == kPipeTwinRefused || pk == kPipeRootRefused) refused_drawn(s.gamePso, pk);
        const BlockCause cause = pk == kPipeTwin        ? kBlockTwinNotReady
                                 : pk == kPipeNeverSeen ? kBlockNeverSeen
                                                        : kBlockTwinRefused;
        not_doubled(s, cause,
                    pk == kPipeTwin        ? "its twin not ready"
                    : pk == kPipeNeverSeen ? "a pipeline never seen made"
                                           : "its twin refused");
        return nullptr;
    }
    const DoubleVerdict v = double_verdict(true, opts.secondDraw, instances == UINT32_MAX ? 0 : instances);
    if (v == DoubleVerdict::kSwitchOff) {  // (the A/B: nothing doubled, every eye the game's: not a blocker)
        leftAlone[static_cast<int>(v)].fetch_add(1, std::memory_order_relaxed);
        stereoRoomDraws.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (v != DoubleVerdict::kDouble) {
        leftAlone[static_cast<int>(v)].fetch_add(1, std::memory_order_relaxed);
        not_doubled(s, kBlockInstances, "more than 2^31 instances");
        return nullptr;
    }
    if (s.split) {  // (focus culling's split: the focus-flag twin, or the eyes alone by the game's pipeline)
        std::shared_ptr<Twin> t;
        AcquireSRWLockShared(&twinLock);
        if (const auto it = twins.find(s.gamePso); it != twins.end()) t = it->second;
        ReleaseSRWLockShared(&twinLock);
        s.splitTwin = t ? t->flagPso.load(std::memory_order_acquire) : nullptr;
        if (!s.splitTwin) {
            if (t && t->flagRefused.load() && !splitOff.exchange(true))
                logf(
                    "d3d12 multiview: focus cull: split OFF for the session (pipeline %p's focus-flag twin refused); "
                    "the "
                    "lists reset from now on double as before",
                    static_cast<void*>(s.gamePso));
            splitBlocked.fetch_add(1, std::memory_order_relaxed);
            splitBlockedFlag.fetch_add(1, std::memory_order_relaxed);
            not_doubled(s, kBlockFlagTwin, "its focus-flag twin not ready (a split list)", indirect);
            return nullptr;
        }
    }
    if (!indirect) stereoRoomDraws.fetch_add(1, std::memory_order_relaxed);
    return twin;
}
// The twin and the focus constants bound for a doubled draw (the eyes and the focus views by its instances' bit 0),
// each only when not bound already: the twin stays bound for the list's next doubled draw (the game's pipeline is bound
// again before any draw that isn't doubled: game_pipeline).
bool focus_pass(List* l, ListState& s, ID3D12PipelineState* twin) {
    s.focusSlot = frameSlot.load(std::memory_order_acquire);
    // Focus screen masks: a twin reading masks gets our table (its indices copied first: a dispatch of ours, before
    // the twin is bound). In a heap without our table the flag-0 constants (no slot resolved: the eye masks).
    bool masksOff = false;
    s.maskBound = 2;
    if (opts.screenMasks && s.maskIndex != UINT32_MAX) {
        if (s.maskFor != s.gamePso) {
            s.maskInfo = twin_masks(s.gamePso);
            s.maskFor = s.gamePso;
        }
        if (s.maskInfo && !s.maskInfo->reads.empty()) {
            s.maskBound = mask_bind(l, s, *s.maskInfo, s.focusSlot);
            masksOff = s.maskBound != 2;
        }
    }
    if (s.boundTwin != twin) {
        psoOriginal(l, twin);
        s.boundTwin = twin;
        bump(kTwinBinds);
    }
    if (s.cbvSlot != s.focusSlot || s.cbvMasksOff != masksOff) {
        l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv_at(s.focusSlot, !masksOff));
        s.cbvSlot = s.focusSlot;
        s.cbvMasksOff = masksOff;
    }
    ++s.passFocusDraws;
    return !masksOff;  // (false: the flag-0 constants bound, focus views only from an instance's bit)
}
void game_pipeline(List* l, ListState& s) {  // the game's own pipeline back where a twin was left bound
    if (!s.boundTwin) return;
    psoOriginal(l, s.gamePso);
    s.boundTwin = nullptr;
}
void doubled(const ListState&) {
    doubledAll.fetch_add(1, std::memory_order_relaxed);
}

void first_doubled(const char* what, UINT instances) {
    if (say(kSayDoubled, 2))
        logf(
            "d3d12 multiview: first stereo %s doubled: %u instance(s) drawn as %u by its twin, one draw (eyes in slice "
            "0, focus views in slice 1); StartInstanceLocation as the game gave it",
            what, instances, 2 * instances);
}
// A split list's stereo draw (focus culling): the game's pipeline draws the eyes, its focus-flag twin the focus views
// with the same arguments (row 6.x 1 in the focus constants). `focusDraw` may draw from other arguments (stage 3).
// Texture detail per view (splitEyesTwin): the flag twin draws the eyes too, with the flag-0 constants (its eyes' mip
// bias; positions and targets as the game's), every stereo draw of the list alike, then the focus constants again.
// Focus screen masks with no slot of ours to read here (mask_bind 1: no slot resolved, masks suspended, a heap without
// our table or another heap): the focus views drawn with flag 1 and no slot resolved, reading the eye masks. Only with
// no table bound at all (0) is the draw a blocker.
// (debug level) the first eye draw by a flag twin that reads mask slot 0: its flag-0 constants' row 7 (6.x the flag,
// 7.z/w the resolved bits) and its remap rows, as the frame slot holds them now: an eye must read the game's masks.
std::atomic<bool> eyesTwinMaskSaid{false};
void eyes_twin_mask_rows(const ListState& s) {
    if (!log_debug() || !s.maskInfo || !constantsMapped) return;
    bool slot0 = false;
    for (const dxil::MaskRead& m : s.maskInfo->reads) slot0 = slot0 || m.slot == 0;
    if (!slot0 || eyesTwinMaskSaid.exchange(true)) return;
    float r[kRows * 4];
    std::memcpy(r, constantsMapped + (s.focusSlot * kViewsPerFrame + 0) * kCbvBytes, sizeof(r));
    uint32_t bits[2];
    std::memcpy(bits, r + 30, sizeof(bits));
    logd(
        "d3d12 multiview: periphery texture detail: the first eye draw by a flag twin reading mask slot 0 (pipeline "
        "%p): flag-0 row 6 %g %g %g %g, row 7 %g %g bits %08x %08x; clip rows %g %g %g %g / %g %g %g %g; pixel map "
        "rows %g %g %g %g %g %g / %g %g %g %g %g %g",
        static_cast<void*>(s.gamePso), r[24], r[25], r[26], r[27], r[28], r[29], bits[0], bits[1], r[0], r[1], r[2],
        r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[16], r[17], r[18], r[19], r[20], r[21]);
}
template <class Eyes, class Focus>
bool split_draw(List* l, ListState& s, Eyes eyes, Focus focusDraw) {  // (false: the focus call not made)
    bool ok;
    if (s.splitEyesTwin) {
        ok = focus_pass(l, s, s.splitTwin);  // (the twin, its mask table when it reads one)
        l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv_at(s.focusSlot, false));
        eyes();
        mipEyeDraws.fetch_add(1, std::memory_order_relaxed);
        if (!eyesTwinMaskSaid.load(std::memory_order_relaxed)) eyes_twin_mask_rows(s);
        l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv_at(s.focusSlot, ok));
    } else {
        game_pipeline(l, s);
        eyes();
        ok = focus_pass(l, s, s.splitTwin);
    }
    if (!ok && s.maskBound == 1 && !splitMasksBlock.load(std::memory_order_relaxed)) {
        l->SetGraphicsRootConstantBufferView(s.rootIndex, focus_no_masks_cbv(s.focusSlot));
        s.cbvSlot = UINT32_MAX;  // (not focus_pass's constants: bound again at the list's next doubled draw)
        splitEyeMasks.fetch_add(1, std::memory_order_relaxed);
        const uint8_t why = s.maskOff < kMaskOffs ? s.maskOff : kMaskOffNoTable;
        static std::atomic<int> saidBy[kMaskOffs] = {};
        if (splitEyeMasksBy[why].fetch_add(1, std::memory_order_relaxed), saidBy[why].fetch_add(1) < 2)
            logf(
                "d3d12 multiview: focus cull: a split draw whose twin reads masks, with no mask slot of ours to read "
                "here (%s): its focus views drawn with the focus constants and no slot resolved (the eye masks), not "
                "a blocker",
                kMaskOffNames[why]);
        ok = true;
    }
    bool focus = false;
    if (!ok) {
        splitBlocked.fetch_add(1, std::memory_order_relaxed);
        splitBlockedNoTable.fetch_add(1, std::memory_order_relaxed);
        not_doubled(s, kBlockNoTable, "a split draw without its focus constants (the mask table not bound)", true);
    } else if (!splitNoFocus.load(std::memory_order_relaxed)) {
        focusDraw();
        focus = true;
    }
    note_draw(s, false);
    doubled(s);
    return focus;
}
void STDMETHODCALLTYPE drawHook(List* l, UINT v, UINT i, UINT sv, UINT si) {
    if (!ownCalls) aa_fire(l, true);  // (focus_aa armed for this list: before the game's draw)
    HookClock clock(kHookLists);
    ListState& s = state_of(l);
    if (s.plainTargetsN && !ownCalls) note_plain_targets(s);
    ID3D12PipelineState* twin = before_draw(l, s, i);
    // (the GPU profile's P5: stereo direct draws for the eyes only, as P2 draws them)
    if (twin && s.doubling && !prof::phase_draws_eyes_only(s.profPhase)) {  // one draw, four views: 2 x id + focus
        if (s.split) {  // (focus culling's split: the eyes by the game's pipeline, the focus views by its flag twin)
            const auto again = [&] { drawOriginal(l, v, i, sv, si); };
            split_draw(l, s, again, again);
            splitDraws.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        focus_pass(l, s, twin);
        drawOriginal(l, v, 2 * i, sv, si);
        note_draw(s, false);
        bump(kDoubledDraws);
        doubled(s);
        return first_doubled("draw", i);
    }
    game_pipeline(l, s);
    s.lastDraw = {false, v, i, sv, si, 0};
    drawOriginal(l, v, i, sv, si);
    const UINT none[3] = {};
    const PostOutcome o = post_after(l, s, false, v, i, none, [&](const PostPlan&) { drawOriginal(l, v, i, sv, si); });
    const uint32_t drawn = s.passFocusDraws;
    if (o == PostOutcome::kNotPost) per_eye_after(l, s, [&] { drawOriginal(l, v, i, sv, si); });
    // (kept single by stage 1, or a full-screen draw it left to stage 2 that stage 2 didn't take: slice 0 only)
    note_draw(s,
              o == PostOutcome::kKeptSingle || (o == PostOutcome::kNotPost && s.postWhy && s.passFocusDraws == drawn));
    return hand_back_after(l, s);
}
void STDMETHODCALLTYPE drawIndexedHook(List* l, UINT c, UINT i, UINT si, INT bv, UINT sinst) {
    if (!ownCalls) aa_fire(l, true);  // (focus_aa armed for this list: before the game's draw)
    HookClock clock(kHookLists);
    ListState& s = state_of(l);
    if (s.plainTargetsN && !ownCalls) note_plain_targets(s);
    ID3D12PipelineState* twin = before_draw(l, s, i);
    if (twin && s.doubling && !prof::phase_draws_eyes_only(s.profPhase)) {  // (P5: as drawHook)
        if (s.split) {                                                      // (as drawHook)
            const auto again = [&] { drawIndexedOriginal(l, c, i, si, bv, sinst); };
            split_draw(l, s, again, again);
            splitDraws.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        focus_pass(l, s, twin);
        drawIndexedOriginal(l, c, 2 * i, si, bv, sinst);
        note_draw(s, false);
        bump(kDoubledDraws);
        doubled(s);
        return first_doubled("indexed draw", i);
    }
    game_pipeline(l, s);
    s.lastDraw = {true, c, i, si, sinst, bv};
    drawIndexedOriginal(l, c, i, si, bv, sinst);
    const UINT none[3] = {};
    const PostOutcome o =
        post_after(l, s, false, c, i, none, [&](const PostPlan&) { drawIndexedOriginal(l, c, i, si, bv, sinst); });
    const uint32_t drawn = s.passFocusDraws;
    if (o == PostOutcome::kNotPost) per_eye_after(l, s, [&] { drawIndexedOriginal(l, c, i, si, bv, sinst); });
    // (kept single by stage 1, or a full-screen draw it left to stage 2 that stage 2 didn't take: slice 0 only)
    note_draw(s,
              o == PostOutcome::kKeptSingle || (o == PostOutcome::kNotPost && s.postWhy && s.passFocusDraws == drawn));
    return hand_back_after(l, s);
}
struct ArgPlan;
int arg_plan(const ListState& s, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args, UINT64 argOffset,
             ID3D12Resource* count, UINT64 countOffset, ArgPlan& plan);
bool arg_copy(List* l, ListState& s, const ArgPlan& plan, ID3D12Resource*& copy, UINT64& copyOffset);
int arg_batch(List* l, ListState& s, const ArgPlan& plan, ID3D12Resource*& copy, UINT64& copyOffset);
void ei_left(const ListState& s, int why, bool counted);
struct ArgPlan {
    IndirectLayout lay;
    UINT max = 0;
    ID3D12Resource *args = nullptr, *count = nullptr;
    UINT64 argOffset = 0, countOffset = 0, bytes = 0, groups = 0, blocks = 0;
};
void STDMETHODCALLTYPE indirectHook(List* l, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args,
                                    UINT64 argOffset, ID3D12Resource* count, UINT64 countOffset) {
    HookClock clock(kHookLists);
    ListState& s = state_of(l);
    if (s.plainTargetsN && !ownCalls) note_plain_targets(s);
    if (!ownCalls) cull_indirect(s);  // (focus culling: an indirect dispatch on its buffers)
    ID3D12PipelineState* twin = before_draw(l, s, UINT32_MAX, true);
    // Under a twin: the commands run from our copy of their arguments, each InstanceCount doubled on the GPU (the
    // count buffer as the game wrote it; a signature's own root arguments set per command as before, ours a parameter
    // no signature names). One that can't be copied is a blocker (counted, the reason logged).
    if (twin) {
        ArgPlan plan;
        const int why = arg_plan(s, sig, max, args, argOffset, count, countOffset, plan);
        if (why == kEiNotDraw) {
            twin = nullptr;  // (it draws nothing: as the game made it in either mode)
        } else {
            stereoRoomDraws.fetch_add(1, std::memory_order_relaxed);
            if (s.split && s.doubling && !prof::phase_ei_eyes_only(s.profPhase)) {
                // Focus culling's split: no argument copy, no doubled instances: the game's call for the eyes, the
                // same call under the flag twin for the focus views.
                ei_cut(s, kEiCutOtherEi);
                const bool focus = split_draw(
                    l, s, [&] { indirectOriginal(l, sig, max, args, argOffset, count, countOffset); },
                    [&] {  // (stage 3: from our culled commands when they're there)
                        if (!cull_focus_ei(l, s, sig, max, args, argOffset, count, countOffset))
                            indirectOriginal(l, sig, max, args, argOffset, count, countOffset);
                    });
                if (!focus) cullDrawsLeft[kLeftNoFocusCall].fetch_add(1, std::memory_order_relaxed);
                unknownWrites.fetch_add(1, std::memory_order_relaxed);
                splitIndirect.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            ID3D12Resource* copy = nullptr;
            UINT64 copyOffset = 0;
            if (why != kEiLefts) {
                ei_left(s, why, true);
            } else if (s.doubling && !prof::phase_ei_eyes_only(s.profPhase)) {  // (the GPU profile's P4: eyes only)
                // (batched: joins the list's run, or opens one; -1: this one copied alone, as with batching off)
                const int batched = opts.eiBatch ? arg_batch(l, s, plan, copy, copyOffset) : -1;
                bool copied = batched == 1;
                if (batched < 0) {
                    const uint64_t timed = prof_begin(l, s);
                    copied = arg_copy(l, s, plan, copy, copyOffset);
                    if (copied) prof::end(l, timed, prof::kArgCopy);
                }
                if (copied) {
                    focus_pass(l, s, twin);
                    indirectOriginal(l, sig, max, copy, copyOffset, count, countOffset);
                    note_draw(s, false);
                    unknownWrites.fetch_add(1, std::memory_order_relaxed);
                    bump(kDoubledIndirect);
                    doubled(s);
                    return;
                }
            }
        }
    }
    ei_cut(s, kEiCutOtherEi);  // (its commands may write what a later ExecuteIndirect of the run reads)
    game_pipeline(l, s);
    indirectOriginal(l, sig, max, args, argOffset, count, countOffset);
    note_draw(s, false);
    unknownWrites.fetch_add(1, std::memory_order_relaxed);  // (its commands' UAV writes aren't enumerated)
    if (!twin) per_eye_after(l, s, [&] { indirectOriginal(l, sig, max, args, argOffset, count, countOffset); });
}

void STDMETHODCALLTYPE copyResourceHook(List* l, ID3D12Resource* dst, ID3D12Resource* src) {
    HookClock clock(kHookLists);
    if (ownCalls) return copyResourceOriginal(l, dst, src);
    ei_cut(state_of(l), kEiCutWrite);
    if (aa_auto()) note_any_write(state_of(l), dst);
    Room ra, rb;
    const bool a = room_of(dst, &ra), b = room_of(src, &rb);
    if (a) flush_writes(state_of(l));
    if (a == b) {  // (both rooms: every subresource, slice 1's too)
        copyResourceOriginal(l, dst, src);
        if (a) note_write(&state_of(l), dst, true, nullptr, nullptr, src);
        if (!a) cull_copy(l, dst, 0, src, 0, 0, true);  // (focus culling: a copy into a culling buffer, into ours too)
        return;
    }
    if (a)
        note_write(&state_of(l), dst, false, nullptr,
                   "CopyResource from a texture outside the room (slice 1 not written)");
    if (b) note_copied_from(dst, src);
    // One has two slices, the other one: slice 0, every mip (subresource m of each: mip m of slice 0; no planes).
    const uint32_t mips = a ? ra.mips : rb.mips;
    Own own;  // (our copies: not the table census's)
    for (uint32_t m = 0; m < mips; ++m) {
        D3D12_TEXTURE_COPY_LOCATION to{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        to.SubresourceIndex = from.SubresourceIndex = m;
        if (safe_copy(kSiteNarrowCopy, to, 0, 0, 0, from, nullptr)) l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    bump(kCopiesNarrowed);
    if (b && !a) final_from_copy(l, dst, src, D3D12_RESOURCE_STATE_COPY_SOURCE, "CopyResource");
    if (say(kSayCopy, 4))
        logf("d3d12 multiview: CopyResource %p -> %p (one of them a room texture): copied slice 0 only (%u mip(s))",
             static_cast<void*>(src), static_cast<void*>(dst), mips);
}

// ---- slice 1's states, and the debug compose ----

struct Debug {
    std::mutex rawLock;          // raw, rawFormat, w, h (the game's threads and the compositor's)
    ComPtr<ID3D12Resource> raw;  // slice 1's focus views, copied from the game's target (its format)
    DXGI_FORMAT rawFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t rawW = 0, rawH = 0;
    uint32_t w = 0, h = 0;
    Geometry rawGeometry;    // the frame the last copy's focus passes were drawn with (under rawLock)
    Geometry imageGeometry;  // ... the image debug_image last answered (under rawLock)
    bool imageGeometryKnown = false;
    uint64_t imageSerial = 0;  // the copies recorded up to the image debug_image last answered (under rawLock)
    std::atomic<uint64_t> copies{0};
    std::atomic<uint64_t> copyFrame{0};  // the frame the last copy was recorded in
    std::mutex composeLock;        // the compositor's side
    ComPtr<ID3D12Resource> image;  // the focus image: the submitted swap chain image's format (focus_image_formats)
    ComPtr<ID3D12Resource> stage;  // the debug view's UAV target in that format's group, copied into the image
    uint64_t composed = 0;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12CommandAllocator> allocators[3];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    std::mutex graveLock;
    std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>>
        grave;  // released this many frames on (lists may use them)
};
Debug debug;
ComPtr<ID3D12Device> device;
ComPtr<ID3D12CommandQueue> queue;
constexpr uint64_t kGraveFrames = 16;

void bury(ComPtr<ID3D12Resource> r) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(debug.graveLock);
    debug.grave.emplace_back(frames.load() + kGraveFrames, std::move(r));
}

bool is_typeless(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return true;
        default:
            return false;
    }
}

DXGI_FORMAT readable(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        default:
            return f;
    }
}

// The debug copy: slice 1's focus views (subresource of mip 0, slice 1), taken from `state` (slice 1's, as mirrored).
// sub >= 0: that subresource of a texture of one slice (the final pass's texture of ours, its focus views at 0,0).
void debug_copy(List* l, ID3D12Resource* target, const Room& room, D3D12_RESOURCE_STATES state, uint32_t slot,
                int sub = -1) {
    Geometry g;
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[slot % kFrames];  // (the pass's focus draws read this slot's constants)
    ReleaseSRWLockShared(&geometryLock);
    if (!g.focusW || !g.focusH || !device) return;
    ComPtr<ID3D12Resource> raw;
    {
        std::lock_guard<std::mutex> lock(debug.rawLock);
        if (!debug.raw || debug.rawFormat != room.format || debug.rawW != 2 * g.eyeW || debug.rawH != g.eyeH) {
            Own own;
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                        0,
                                        2ull * g.eyeW,
                                        g.eyeH,
                                        1,
                                        1,
                                        room.format,
                                        {1, 0},
                                        D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> made;
            if (!vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramDebugRaw) ||
                FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&made))))
                return;
            bury(std::move(debug.raw));  // (a list recorded before may still copy into it)
            debug.raw = made;
            debug.rawFormat = room.format;
            debug.rawW = 2 * g.eyeW;
            debug.rawH = g.eyeH;
        }
        raw = debug.raw;
        debug.w = 2 * g.focusW;
        debug.h = g.focusH;
        debug.rawGeometry = g;
    }
    const UINT second = sub >= 0 ? static_cast<UINT>(sub) : subresource(0, 1, 0, room.mips, 2);
    if (room.samples >
        1) {  // MSAA: slice 1 resolved whole into our single-sample copy (the focus views at its top left)
        D3D12_RESOURCE_BARRIER rb[2] = {};
        rb[0].Transition = {target, second, state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
        rb[1].Transition = {raw.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RESOLVE_DEST};
        const bool moveSource = state != D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        if (!safe_barriers(kSiteDebugCopy, rb, 2) ||
            !safe_resolve(kSiteDebugCopy, raw.Get(), 0, target, second, readable(room.format)))
            return;
        barrierOriginal(l, 1, &rb[moveSource ? 0 : 1]);
        if (moveSource) barrierOriginal(l, 1, &rb[1]);
        l->ResolveSubresource(raw.Get(), 0, target, second, readable(room.format));
        std::swap(rb[0].Transition.StateBefore, rb[0].Transition.StateAfter);
        std::swap(rb[1].Transition.StateBefore, rb[1].Transition.StateAfter);
        barrierOriginal(l, 1, &rb[1]);
        if (moveSource) barrierOriginal(l, 1, &rb[0]);
        debug.copies.fetch_add(1);
        debug.copyFrame.store(frames.load());
        if (say(kSayDebug, 2))
            logf(
                "d3d12 multiview: debug: the focus views resolved from %p's slice 1 (%u samples, fmt %d) as its pass "
                "ended",
                static_cast<void*>(target), room.samples, static_cast<int>(room.format));
        return;
    }
    D3D12_RESOURCE_BARRIER to{}, back{};
    to.Transition = {target, second, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    back.Transition = {target, second, D3D12_RESOURCE_STATE_COPY_SOURCE, state};
    const bool move = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
    const D3D12_TEXTURE_COPY_LOCATION dst{raw.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = second;
    const D3D12_BOX box{0, 0, 0, 2 * g.focusW, g.focusH, 1};
    if (!safe_barriers(kSiteDebugCopy, &to, 1) || !safe_copy(kSiteDebugCopy, dst, 0, 0, 0, src, &box)) return;
    if (move) barrierOriginal(l, 1, &to);
    {
        Own own;
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    if (move) barrierOriginal(l, 1, &back);
    debug.copies.fetch_add(1);
    debug.copyFrame.store(frames.load());
    if (say(kSayDebug, 2))
        logf("d3d12 multiview: debug: the focus views copied from %p's slice 1 (%ux%u, fmt %d) as its pass ended",
             static_cast<void*>(target), 2 * g.focusW, g.focusH, static_cast<int>(room.format));
}

// Slice 1's freshness through the game's transitions of slice 0 (mip 0, or the whole texture): a write window opened, or
// closed with no write seen (an unseen writer: slice 0 only). Its input: a colour room texture made readable in the same
// call (or a texture copied from one), the most colour-like that copies into it.
void freshness_barriers(const D3D12_RESOURCE_BARRIER* b, UINT n) {
    constexpr D3D12_RESOURCE_STATES kRead =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* inputs[8];
    uint32_t nInputs = 0;
    bool any = false;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !x.Transition.pResource ||
            (x.Transition.Subresource != 0 && x.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))
            continue;
        ID3D12Resource* r = x.Transition.pResource;
        const bool room = room_of(r);
        if (room) any = true;
        if ((x.Transition.StateAfter & kRead) && !write_state(x.Transition.StateAfter) && nInputs < 8) {
            if (room) {
                inputs[nInputs++] = r;
            } else {
                AcquireSRWLockShared(&freshLock);
                const auto it = copiedFrom.find(r);
                if (it != copiedFrom.end()) inputs[nInputs++] = it->second;
                ReleaseSRWLockShared(&freshLock);
            }
        }
    }
    if (!any) return;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        Room room;
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
            (x.Transition.Subresource != 0 && x.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) ||
            !room_of(x.Transition.pResource, &room))
            continue;
        ID3D12Resource* from = nullptr;
        uint32_t fromSamples = 0;
        int best = 0;
        for (uint32_t k = 0; k < nInputs; ++k) {  // (its own format first, then the most colour-like)
            Room in;
            if (inputs[k] == x.Transition.pResource || !room_of(inputs[k], &in) ||
                !copy_compatible(in.format, room.format))
                continue;
            const int score = (in.format == room.format ? 100 : 0) + colour_rank(in.format);
            if (score <= best) continue;
            best = score;
            from = inputs[k];
            fromSamples = in.samples;
        }
        const uint64_t seq = writeSeq.fetch_add(1) + 1;
        AcquireSRWLockExclusive(&freshLock);
        SliceWrites& w = freshness[x.Transition.pResource];
        const bool unseen = slice_transition(w, seq, x.Transition.StateBefore, x.Transition.StateAfter,
                                             unknownWrites.load(std::memory_order_relaxed), from, fromSamples);
        const void* input = w.from;
        ReleaseSRWLockExclusive(&freshLock);
        if (unseen) graph_wrote(x.Transition.pResource, input);
    }
}
void STDMETHODCALLTYPE barrierHook(List* l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    HookClock clock(kHookLists);
    if (ownCalls || !b || !n) return barrierOriginal(l, n, b);
    flush_writes(state_of(l));  // (the draws before it wrote first: a write window it closes saw them)
    // Each transition of one subresource of a room texture (slice 0's, as the game knows it) mirrored to slice 1's same
    // mip: slice 1 follows slice 0's states. ALL_SUBRESOURCES covers both already.
    D3D12_RESOURCE_BARRIER local[16];
    std::vector<D3D12_RESOURCE_BARRIER> more;
    UINT extra = 0;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        Room room;
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
            x.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
            !room_of(x.Transition.pResource, &room) || x.Transition.Subresource >= room.mips)
            continue;
        D3D12_RESOURCE_BARRIER m = x;
        m.Transition.Subresource = subresource(x.Transition.Subresource, 1, 0, room.mips, 2);
        if (!safe_barriers(kSiteMirror, &m, 1)) continue;
        if (extra < 16)
            local[extra] = m;
        else
            more.push_back(m);
        ++extra;
    }
    if (!extra) {
        barrierOriginal(l, n, b);
    } else {
        std::vector<D3D12_RESOURCE_BARRIER> all(b, b + n);
        all.insert(all.end(), local, local + std::min<UINT>(extra, 16));
        all.insert(all.end(), more.begin(), more.end());
        barrierOriginal(l, static_cast<UINT>(all.size()), all.data());
        bump(kBarriersMirrored, extra);
    }
    // The pass's debug target: its slice 1's state follows the game's barriers on it (whole, or subresource 0 mirrored).
    ListState& s = state_of(l);
    cull_barriers(l, s, n, b);  // (focus culling: the game's barriers on its culling buffers, on ours too)
    if (s.eiBatch.open)  // (a write to the run's buffers that a later ExecuteIndirect reads: a barrier ends the run)
        for (UINT i = 0; i < n; ++i)
            if (ei_batch_cut(b[i], s.eiBatch.args, s.eiBatch.count)) {
                ei_cut(s, kEiCutBarrier);
                break;
            }
    // Indirect argument buffers' states (the argument copy reads them): a transition into or out of INDIRECT_ARGUMENT.
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
            !((x.Transition.StateBefore | x.Transition.StateAfter) & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))
            continue;
        bool found = false;
        for (auto& [r, st] : s.argStates)
            if (r == x.Transition.pResource) st = x.Transition.StateAfter, found = true;
        if (!found && s.argStates.size() < 64)
            s.argStates.emplace_back(x.Transition.pResource, x.Transition.StateAfter);
    }
    if (opts.stages & kStagePost) freshness_barriers(b, n);
    if (opts.stages & kStagePost) {  // (F1b: a veil's state when a doubled pass reads it; stage 3's sources)
        const int64_t t0 = ticks();
        for (UINT i = 0; i < n; ++i) {
            const D3D12_RESOURCE_BARRIER& x = b[i];
            if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !x.Transition.pResource) continue;
            ID3D12Resource* r = x.Transition.pResource;
            if (x.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
                s.states.erase(s.states.lower_bound({r, 0}), s.states.upper_bound({r, UINT_MAX}));
            s.states[{r, x.Transition.Subresource}] = x.Transition.StateAfter;
        }
        recBarriers.fetch_add(n, std::memory_order_relaxed);
        recBarrierTicks.fetch_add(static_cast<uint64_t>(ticks() - t0), std::memory_order_relaxed);
    }
    if (!s.debugTarget) return;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        if (x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && x.Transition.pResource == s.debugTarget &&
            (x.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || x.Transition.Subresource == 0))
            s.debugState = x.Transition.StateAfter;
    }
}

// ---- focus culling (Options::focusCull; d3d12_focus_cull_logic.h) ----
//
// The game's GPU instance culling, found by its shader's reflection (cull::cull_shape, cull::finalize_shape), is run
// again right after each of its dispatches in the game's own list: the same pipeline, root signature and tables, all of
// the game's constants with the two frustums of a dual-frustum dispatch remapped to the focus boxes, the outputs into
// buffers of ours (visible instances, counts, stats). Its finalize runs again into our commands. Every barrier and copy
// the game records on its culling buffers is recorded on ours too, one for one, so ours are always in the game's state.
//
// A game may run several cullings with buffers of their own (ACE: two sets used in turn, frames in flight): each is a
// setup, keyed by its visible-instances buffer, with its own buffers of ours made at the game's sizes. Setups are
// capped (count and bytes: one past the cap isn't culled, its focus draws read the game's commands) and let go when
// unused for a while.

enum CullBuf : uint32_t { kCullInstances, kCullCounts, kCullCommands0, kCullCommands1, kCullBufs };
const char* const kCullBufNames[kCullBufs] = {"visible instances", "counts", "commands", "commands (second)"};

struct CullPipe {
    bool finalize = false;
    cull::CullShape cull;
    cull::FinalizeShape fin;
};
struct CullBuffer {
    // The game's, held while followed (a reference of ours: its address can't come back as another buffer while we
    // compare against it); its address and size as they were then. (under fc.lock)
    ID3D12Resource* game = nullptr;
    ComPtr<ID3D12Resource> gameRef;
    D3D12_GPU_VIRTUAL_ADDRESS gameVa = 0;
    ComPtr<ID3D12Resource> ours;  // made at the game's first barrier or copy on it after it was followed, in COMMON
    std::atomic<ID3D12Resource*> oursRaw{nullptr};
    D3D12_GPU_VIRTUAL_ADDRESS oursVa = 0;
    uint64_t bytes = 0;  // the game's
    uint64_t oursBytes = 0;
};
struct CullSetup {
    uint32_t id = 0;
    CullBuffer bufs[kCullBufs];
    std::atomic<uint64_t> lastFrame{0};
    std::atomic<bool> refused{false};  // past the cap, or a Hi-Z culling with two frustums: not culled
    std::atomic<bool> cullOk{false};   // its culling since the counts' template copy all made again
    // (stage 3, per commands buffer) whether our last finalize into it was whole (a whole culling before it, no other
    // writer since): as recorded (-1 none yet, 0 no, 1 yes; the focus draws recorded now read ours only on 1), and as
    // submitted (the same, in submission order: a list drawing from ours submitted on anything but 1 is a violation).
    // Ours are written right after the game's in its own list, so on the GPU they hold the same finalize's commands.
    std::atomic<int> recordedWhole[2] = {-1, -1};
    std::atomic<int> submittedWhole[2] = {-1, -1};  // (written under fc.lock)
    // After an order violation: suspended until kCullResumeAfter whole finalizes in a row are submitted, then resumed;
    // past kCullMostResumes resumes a minute, not culled for the session. (under fc.lock)
    std::atomic<bool> suspended{false};
    uint32_t wholeRun = 0, resumes = 0;
    uint64_t resumeWindow = 0;
    const char* notWholeWhy = nullptr;  // (the culling dispatch skipped since the counts' copy: its why)
    ListState::CullEvent lastNotWhole;  // (the last not-whole finalize or write submitted)
    bool violationSaid = false;
    std::atomic<bool> dualSeen{false};
    // The frame slot of the focus geometry its last dual culling used (finalize: carried into its event), and the one
    // of the last whole finalize submitted per commands buffer (a focus draw's own compared at its submission).
    std::atomic<uint32_t> cullGeom{UINT32_MAX};
    uint32_t submittedGeom[2] = {UINT32_MAX, UINT32_MAX};  // (under fc.lock)
    uint8_t firstSaid = 0;  // (under fc.lock) a bit per event kind whose first submission was logged
    bool refusedSaid = false;
};
struct CullSample {
    ComPtr<ID3D12Resource> readback;  // the game's commands, then ours (kCullSampleBytes each)
    uint64_t frame = 0, bytes = 0;
    uint32_t stride = 0, setup = 0;
    int at = -1;
    bool pending = false, identity = false;
};
constexpr uint64_t kCullSampleBytes = 64 * 1024;
constexpr uint32_t kCullSamples = 8;
constexpr uint32_t kCullMostSetups = 8;             // (a ninth: the one unused longest let go, else not culled)
constexpr uint64_t kCullMostBytes = 1024ull << 20;  // ours in all (and each through the memory guard)
constexpr uint64_t kCullIdleFrames = 300;           // a setup unused this long is let go
struct FocusCull {
    SRWLOCK lock = SRWLOCK_INIT;  // pipes, setups and their buffers, samples, stats
    std::unordered_map<const void*, std::shared_ptr<const CullPipe>> pipes;
    std::unordered_map<uint64_t, std::shared_ptr<const CullPipe>> byHash;  // (null: not one)
    // Every compute pipeline's UAV bindings and the culling chain's names among them (its reflection; none: not read,
    // a write anywhere taken as possible); those whose reflection is pending (queued for the worker: a dispatch of one
    // reads it at once instead), by a sequence number.
    struct Uavs {
        std::vector<cull::UavBinding> uavs;
        std::string chain;
        uint64_t hash = 0;  // (its CS's FNV-1a: the lines name it)
    };
    std::unordered_map<const void*, std::shared_ptr<const Uavs>> uavsOf;
    std::unordered_map<uint64_t, std::shared_ptr<const Uavs>> uavsByHash;
    std::atomic<uint64_t> uavsKnown{0}, reflectedInline{0};
    struct Pending {
        std::shared_ptr<const std::vector<uint8_t>> cs;
        uint64_t seq = 0;
    };
    std::unordered_map<const void*, Pending> pending;
    uint64_t pendingSeq = 0;
    // Our views in fixed slots at the end of a heap's tail (HeapRec::cullAt): one per view of ours (resource, kind,
    // desc), written once; let go with its buffer, its slot free again after the frames that may read it.
    struct FixedView {
        std::weak_ptr<HeapRec> heap;
        ID3D12Resource* ours = nullptr;
        uint8_t kind = 0;  // 1 SRV, 2 UAV
        uint8_t desc[sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) > sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)
                         ? sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC)
                         : sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)] = {};
        bool hasDesc = false, live = false;
        uint32_t slot = 0;       // (from the heap's start)
        uint64_t freeAfter = 0;  // (a let-go one: its frame)
    };
    std::vector<FixedView> fixedViews;
    std::atomic<uint64_t> fixedHits{0}, ringViews{0}, eyesFrustums{0};
    std::unordered_map<ID3D12Resource*, std::shared_ptr<CullSetup>> setups;  // by the game's visible instances
    struct Followed {
        std::shared_ptr<CullSetup> setup;
        uint32_t at = 0;
    };
    std::unordered_map<ID3D12Resource*, Followed> followed;  // every game buffer followed -> its setup
    std::atomic<uint32_t> followedN{0};
    uint32_t nextId = 0;
    uint64_t oursBytes = 0;
    ComPtr<ID3D12Resource> stats;  // ours, always UNORDERED_ACCESS (nothing reads it: its counters wrap)
    uint64_t statsBytes = 0;
    std::atomic<bool> off{false};
    std::atomic<uint64_t> cullPipes{0}, finalizePipes{0}, dispatches{0}, dual{0}, finalizes{0}, barriers{0}, copies{0},
        skipped{0}, samples{0}, proofPass{0}, proofCheck{0}, setupsMade{0}, setupsRefused{0}, setupsLetGo{0},
        refollows{0}, notCulled{0};
    std::mutex whyLock;
    std::string lastWhy;  // the last skip's reason (the per-second line)
    CullSample sample[kCullSamples];
    uint32_t sampleNext = 0;
    uint64_t lastSampleTick = 0;
    cull::Compare last;
    std::vector<uint32_t> lastGame, lastOurs;
    FocusCullTest test;
    std::atomic<int> barrierIndex{0};  // mirrored barriers counted since set_focus_cull (the test's control)
    std::atomic<uint64_t> dropped{0};
} fc;

// A list's event on a setup's commands (CullEvent), in its order; the same as the last one not again. At the cap a
// list draws from the game's commands (cull_focus_ei), so no event it needs is ever left out.
constexpr size_t kCullMostEvents = 16384;
constexpr uint32_t kCullResumeAfter = 8, kCullMostResumes = 3;
void cull_event(ListState& s, const std::shared_ptr<CullSetup>& set, uint8_t slot, uint8_t kind,
                const char* what = nullptr, const char* detail = nullptr, const void* by = nullptr,
                uint32_t geom = UINT32_MAX) {
    if (!s.cullEvents.empty()) {
        const ListState::CullEvent& b = s.cullEvents.back();
        if (b.setup == set && b.slot == slot && b.kind == kind && b.geom == geom) return;
    }
    s.cullEvents.push_back({set, slot, kind, what, detail, by, frames.load(std::memory_order_relaxed), geom});
}
std::atomic<bool> cullShed{false};  // (the memory guard shedding: culling off, our buffers let go)
bool cull_on() {
    return focusCullMode.load(std::memory_order_relaxed) == 1 && !fc.off.load(std::memory_order_relaxed) &&
           !cullShed.load(std::memory_order_relaxed);
}
thread_local bool cullSkipped = false;  // (a culling or finalize dispatch of this call not made again)
thread_local const char* cullSkipWhy = nullptr;  // (... and why)
void cull_off(const char* why) {
    cullSkipped = true;
    cullSkipWhy = why;
    if (fc.off.exchange(true)) return;
    logf("d3d12 multiview: focus cull: OFF for the session (%s); the focus views draw from the eyes' culling", why);
}
// ace_multiview_focus_cull_trace: the frame traced (0: none), armed at the first setup; its events kept in each list's
// order and logged at its submission (cull_submitted).
std::atomic<uint64_t> cullTraceFrame{0};
std::atomic<uint64_t> cullSubmissions{0};
bool cull_tracing() {
    const uint64_t f = cullTraceFrame.load(std::memory_order_relaxed);
    return f && frames.load(std::memory_order_relaxed) == f;
}
void cull_trace(ListState& s, const char* format, ...) {
    if (!cull_tracing() || s.cullTrace.size() >= 4096) return;
    char line[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    s.cullTrace.emplace_back(line);
}
std::shared_ptr<const FocusCull::Uavs> cull_uavs(const void* pso);
// A compute pipeline's CS hash (its reflection's, else the census'), 0: not known.
unsigned long long cs_hash(const void* pso) {
    if (const std::shared_ptr<const FocusCull::Uavs> u = cull_uavs(pso)) return u->hash;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(static_cast<ID3D12PipelineState*>(const_cast<void*>(pso))); it != vsHashes.end())
        h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    return h.first;
}
void cull_skip(const char* why) {
    cullSkipped = true;
    cullSkipWhy = why;
    fc.skipped.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(fc.whyLock);
    if (fc.lastWhy != why) {
        static std::atomic<int> skipSaid{0};
        if (skipSaid.fetch_add(1) < 12)
            logf("d3d12 multiview: focus cull: a culling or finalize dispatch not made again (%s)", why);
        fc.lastWhy = why;
    }
}

std::shared_ptr<const CullPipe> cull_pipe(const void* pso) {
    AcquireSRWLockShared(&fc.lock);
    std::shared_ptr<const CullPipe> p;
    if (const auto it = fc.pipes.find(pso); it != fc.pipes.end()) p = it->second;
    ReleaseSRWLockShared(&fc.lock);
    return p;
}
void cull_forget(const void* pso) {
    AcquireSRWLockExclusive(&fc.lock);
    fc.pipes.erase(pso);
    fc.uavsOf.erase(pso);
    fc.pending.erase(pso);
    ReleaseSRWLockExclusive(&fc.lock);
}
// A compute pipeline's reflection queued for the worker (its sequence number); the worker reads it only if it still is
// (cull_claim): a dispatch of it may have read it first (cull_reflect_now).
uint64_t cull_pend(const void* pso, const std::shared_ptr<const std::vector<uint8_t>>& cs) {
    AcquireSRWLockExclusive(&fc.lock);
    const uint64_t seq = ++fc.pendingSeq;
    fc.pending[pso] = {cs, seq};
    ReleaseSRWLockExclusive(&fc.lock);
    return seq;
}
bool cull_claim(const void* pso, uint64_t seq) {
    AcquireSRWLockExclusive(&fc.lock);
    const auto it = fc.pending.find(pso);
    const bool mine = it != fc.pending.end() && it->second.seq == seq;
    if (mine) fc.pending.erase(it);
    ReleaseSRWLockExclusive(&fc.lock);
    return mine;
}
bool cull_deferred() {
    return fc.test.deferReflection;
}
// A dispatch of a pipeline whose reflection the worker hasn't read yet: read now on this thread (once; a game's first
// frames after a load). False: none pending (not a compute pipeline made while focus culling was on).
bool cull_reflect_now(const void* pso) {
    if (fc.test.noInlineReflection) return false;
    AcquireSRWLockShared(&fc.lock);  // (most calls: a graphics pipeline, never pending)
    const bool any = fc.pending.count(pso) != 0;
    ReleaseSRWLockShared(&fc.lock);
    if (!any) return false;
    std::shared_ptr<const std::vector<uint8_t>> cs;
    AcquireSRWLockExclusive(&fc.lock);
    if (const auto it = fc.pending.find(pso); it != fc.pending.end())
        cs = std::move(it->second.cs), fc.pending.erase(it);
    ReleaseSRWLockExclusive(&fc.lock);
    if (!cs) return false;
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : *cs) h = (h ^ b) * 1099511628211ull;
    std::string text;
    bool read = false;
    const auto ir_of = [&]() -> const std::string& {
        if (!read) text = dxil::disassemble(cs->data(), cs->size()), read = true;
        return text;
    };
    cull_check(pso, h, ir_of);
    if (fc.reflectedInline.fetch_add(1) < 4)
        logf(
            "d3d12 multiview: focus cull: pipeline %p (CS %016llx) dispatched before the worker read its reflection: "
            "read now on the recording thread (its writes judged by it, not taken as anywhere)",
            pso, static_cast<unsigned long long>(h));
    return true;
}
std::shared_ptr<const FocusCull::Uavs> cull_uavs(const void* pso) {
    AcquireSRWLockShared(&fc.lock);
    std::shared_ptr<const FocusCull::Uavs> u;
    if (const auto it = fc.uavsOf.find(pso); it != fc.uavsOf.end()) u = it->second;
    ReleaseSRWLockShared(&fc.lock);
    return u;
}
// (the worker) a compute pipeline's reflection: the culling, its finalize, or neither.
void cull_check(const void* pso, uint64_t hash, const std::function<const std::string&()>& ir) {
    std::shared_ptr<const CullPipe> found;
    std::shared_ptr<const FocusCull::Uavs> uavs;
    bool cached = false;
    AcquireSRWLockShared(&fc.lock);
    if (const auto it = fc.byHash.find(hash); it != fc.byHash.end()) found = it->second, cached = true;
    if (const auto it = fc.uavsByHash.find(hash); it != fc.uavsByHash.end()) uavs = it->second;
    ReleaseSRWLockShared(&fc.lock);
    if (!uavs) {  // (its UAVs, buffers or textures: whether it can write a followed buffer at all)
        const std::string& text = ir();
        if (text.find("; Resource Bindings:") != std::string::npos)
            uavs = std::make_shared<const FocusCull::Uavs>(
                FocusCull::Uavs{cull::uav_bindings(text), cull::chain_uavs(text), hash});
    }
    if (uavs) {
        AcquireSRWLockExclusive(&fc.lock);
        fc.uavsByHash[hash] = uavs;
        fc.uavsOf[pso] = uavs;
        ReleaseSRWLockExclusive(&fc.lock);
        fc.uavsKnown.fetch_add(1);
    }
    if (!cached) {
        const std::string& text = ir();
        auto p = std::make_shared<CullPipe>();
        p->cull = cull::cull_shape(text);
        if (!p->cull.found) {
            p->fin = cull::finalize_shape(text);
            p->finalize = p->fin.found;
        }
        if (p->cull.found || p->finalize) found = p;
        AcquireSRWLockExclusive(&fc.lock);
        fc.byHash[hash] = found;
        ReleaseSRWLockExclusive(&fc.lock);
        if (p->cull.found)
            logf(
                "d3d12 multiview: focus cull: pipeline %p is an instance culling (visibilityGlobals %u B at b%u "
                "space%u; frustums at +%d and +%d, dualFrustumCull at +%d; instanceOutputs u%u, "
                "perActorLodInstanceCount u%u, stats u%u)%s",
                pso, p->cull.cbBytes, p->cull.cb.reg, p->cull.cb.space, p->cull.viewProj, p->cull.mainViewProj,
                p->cull.dual, p->cull.instances.reg, p->cull.counts.reg, p->cull.stats.reg,
                p->cull.hiZ ? "; it reads hiZTexture: a setup it culls with two frustums isn't culled for the focus "
                              "views"
                            : "");
        else if (p->finalize)
            logf(
                "d3d12 multiview: focus cull: pipeline %p is the culling's finalize (perActorLodInstanceCount t%u, "
                "outputCommands u%u: %u B commands, instanceCount at +%d)",
                pso, p->fin.counts.reg, p->fin.commands.reg, p->fin.stride, p->fin.instanceCount);
    }
    if (!found) return;
    (found->finalize ? fc.finalizePipes : fc.cullPipes).fetch_add(1);
    AcquireSRWLockExclusive(&fc.lock);
    fc.pipes[pso] = found;
    ReleaseSRWLockExclusive(&fc.lock);
}

// A followed game buffer: its setup and which of its buffers it is. False: not followed.
bool cull_find(ID3D12Resource* r, std::shared_ptr<CullSetup>& setup, uint32_t& at) {
    if (!r || !fc.followedN.load(std::memory_order_relaxed)) return false;
    AcquireSRWLockShared(&fc.lock);
    const auto it = fc.followed.find(r);
    const bool found = it != fc.followed.end();
    if (found) setup = it->second.setup, at = it->second.at;
    ReleaseSRWLockShared(&fc.lock);
    return found;
}
bool cull_followed(ID3D12Resource* r) {  // (any setup's)
    std::shared_ptr<CullSetup> s;
    uint32_t at = 0;
    return cull_find(r, s, at);
}
// Ours let go (after the frames that may still use it), its bytes out of the counts. (under fc.lock)
void cull_bury(ComPtr<ID3D12Resource>& r, uint64_t bytes) {
    if (!r) return;
    for (FocusCull::FixedView& v : fc.fixedViews)  // (its fixed views: their slots free once no frame reads them)
        if (v.live && v.ours == r.Get())
            v.live = false, v.freeAfter = frames.load(std::memory_order_relaxed) + 2 * kRingFrames + 2;
    vram_unmade(kVramCull, bytes);
    fc.oursBytes -= std::min(fc.oursBytes, bytes);
    bury(std::move(r));
}
void cull_bury_buffer(CullBuffer& b) {  // (under fc.lock) ours and the game's reference both
    if (b.game) fc.followed.erase(b.game), fc.followedN.fetch_sub(1);
    cull_bury(b.ours, b.oursBytes);
    b.oursRaw.store(nullptr);
    b.oursVa = 0;
    b.oursBytes = 0;
    bury(std::move(b.gameRef));
    b.game = nullptr;
    b.gameVa = 0;
}
void cull_let_go(const std::shared_ptr<CullSetup>& s, const char* why) {  // (under fc.lock)
    for (CullBuffer& b : s->bufs) cull_bury_buffer(b);
    fc.setupsLetGo.fetch_add(1);
    logf("d3d12 multiview: focus cull: setup %u let go (%s)", s->id, why);
}
// Setup `s` follows game buffer `r` as its buffer `at` (one in its place before: let go; ours made again only when the
// size changed). False: `r` is another setup's.
bool cull_follow(const std::shared_ptr<CullSetup>& s, uint32_t at, ID3D12Resource* r, uint64_t width) {
    CullBuffer& b = s->bufs[at];
    if (b.game == r) return true;
    if (fc.followed.count(r)) return false;
    const bool again = b.game != nullptr;
    if (b.game) fc.followed.erase(b.game), fc.followedN.fetch_sub(1);
    bury(std::move(b.gameRef));
    if (b.bytes != width) {  // (ours at the game's size: made again only when it changed)
        cull_bury(b.ours, b.oursBytes);
        b.oursRaw.store(nullptr);
        b.oursVa = 0;
        b.oursBytes = 0;
    }
    b.gameRef = r;
    b.game = r;
    b.gameVa = r->GetGPUVirtualAddress();
    b.bytes = width;
    fc.followed[r] = {s, at};
    fc.followedN.fetch_add(1);
    if (again) fc.refollows.fetch_add(1);
    if (at >= kCullCommands0) {  // (a new buffer: no finalize of ours)
        s->recordedWhole[at - kCullCommands0].store(-1);
        s->submittedWhole[at - kCullCommands0].store(-1);
    }
    if (again || at >= kCullCommands0)
        logf("d3d12 multiview: focus cull: setup %u's %s buffer %p (%llu B) followed%s", s->id, kCullBufNames[at],
             static_cast<void*>(r), static_cast<unsigned long long>(width),
             again ? (b.oursRaw.load() ? " in place of another (ours kept: the same size)" : " in place of another")
                   : "");
    return true;
}
uint64_t cull_width(ID3D12Resource* r) {
    D3D12_RESOURCE_DESC d{};
    {
        Own own;
        d = r->GetDesc();
    }
    return d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? d.Width : 0;
}
// A culling dispatch's setup: by its visible-instances buffer, made at its first (the unused one let go past the count
// cap, else not culled), its counts followed. Null: skipped (said).
std::shared_ptr<CullSetup> cull_setup_of(ID3D12Resource* instances, ID3D12Resource* countsBuf, bool dual, bool hiZ) {
    const uint64_t wi = cull_width(instances), wn = cull_width(countsBuf);
    if (!wi || !wn) {
        cull_skip("a culling binding that isn't a buffer");
        return nullptr;
    }
    const uint64_t now = frames.load(std::memory_order_relaxed);
    AcquireSRWLockExclusive(&fc.lock);
    std::shared_ptr<CullSetup> s;
    if (const auto it = fc.setups.find(instances); it != fc.setups.end()) s = it->second;
    if (!s && fc.followed.count(instances)) {
        ReleaseSRWLockExclusive(&fc.lock);
        cull_skip("a visible-instances buffer another setup follows as another of its buffers");
        return nullptr;
    }
    if (!s) {
        if (fc.setups.size() >= kCullMostSetups) {  // (the one unused longest goes, when it has been idle a while)
            auto oldest = fc.setups.begin();
            for (auto it = fc.setups.begin(); it != fc.setups.end(); ++it)
                if (it->second->lastFrame.load() < oldest->second->lastFrame.load()) oldest = it;
            if (oldest->second->lastFrame.load() + 2 * kRingFrames < now) {
                cull_let_go(oldest->second, "unused the longest: a new setup in its place");
                fc.setups.erase(oldest);
            }
        }
        s = std::make_shared<CullSetup>();
        s->id = ++fc.nextId;
        s->lastFrame.store(now);
        const bool full = fc.setups.size() >= kCullMostSetups;
        fc.setups[instances] = s;
        cull_follow(s, kCullInstances, instances, wi);  // (not followed by another: checked above)
        if (opts.focusCullTrace && !fc.setupsMade.load() && !cullTraceFrame.load()) {
            cullTraceFrame.store(now + opts.focusCullTrace);
            logf(
                "d3d12 multiview: focus cull trace: frame %llu traced (ace_multiview_focus_cull_trace=%u frames after "
                "the first setup): each list's events on the followed buffers, logged at its submission",
                static_cast<unsigned long long>(now + opts.focusCullTrace), opts.focusCullTrace);
        }
        fc.setupsMade.fetch_add(1);
        if (full) s->refused.store(true), fc.setupsRefused.fetch_add(1);
        logf(
            "d3d12 multiview: focus cull: setup %u: visible instances %p (%llu B), counts %p (%llu B); its first "
            "dispatch %s%s",
            s->id, static_cast<void*>(instances), static_cast<unsigned long long>(wi), static_cast<void*>(countsBuf),
            static_cast<unsigned long long>(wn), dual ? "with two frustums (the eyes)" : "with one frustum",
            full ? "; NOT culled (8 setups followed: its focus draws read the game's commands)" : "");
    }
    s->lastFrame.store(now);
    if (!cull_follow(s, kCullCounts, countsBuf, wn)) {
        ReleaseSRWLockExclusive(&fc.lock);
        cull_skip("a counts buffer another setup follows");
        return nullptr;
    }
    if (dual && !s->dualSeen.exchange(true) && !s->refused.load())
        logf("d3d12 multiview: focus cull: setup %u culls with two frustums (the eyes)%s", s->id,
             hiZ ? ": with Hi-Z, NOT culled for the focus views (a focus frustum would read the eyes' Hi-Z)" : "");
    if (dual && hiZ && !s->refused.exchange(true)) {
        fc.setupsRefused.fetch_add(1);
        logf(
            "d3d12 multiview: focus cull: setup %u NOT culled (a Hi-Z culling with two frustums: a focus frustum "
            "would read the eyes' Hi-Z); its focus draws read the game's commands",
            s->id);
    }
    ReleaseSRWLockExclusive(&fc.lock);
    return s;
}
// The memory guard: `on`, culling off and every setup let go (ours released after the frames that may still use them:
// a list recorded before still reads them alive), the bytes let go returned; off, culling on again (new setups, ours
// made again at their first culling, the focus draws on the game's commands until a whole finalize of ours is in).
uint64_t cull_shed(bool on) {
    if (!on) {
        cullShed.store(false, std::memory_order_relaxed);
        return 0;
    }
    if (cullShed.exchange(true, std::memory_order_relaxed)) return 0;
    AcquireSRWLockExclusive(&fc.lock);
    const uint64_t bytes = fc.oursBytes;
    for (auto& [instances, set] : fc.setups) cull_let_go(set, "the memory guard: over the OS's budget");
    fc.setups.clear();
    cull_bury(fc.stats, fc.statsBytes);
    fc.statsBytes = 0;
    ReleaseSRWLockExclusive(&fc.lock);
    return bytes;
}
// Each frame: setups unused for a while let go (theirs and the game's buffers released after their frames).
void cull_prune() {
    const uint64_t now = frames.load(std::memory_order_relaxed);
    const uint32_t idle = fc.test.idleFrames ? fc.test.idleFrames : static_cast<uint32_t>(kCullIdleFrames);
    AcquireSRWLockExclusive(&fc.lock);
    for (auto it = fc.setups.begin(); it != fc.setups.end();) {
        if (it->second->lastFrame.load() + idle < now) {
            cull_let_go(it->second, (std::to_string(idle) + " frames unused").c_str());
            it = fc.setups.erase(it);
        } else {
            ++it;
        }
    }
    ReleaseSRWLockExclusive(&fc.lock);
}
// Ours for buffer `at` of setup `s`: made now in COMMON (a buffer's only initial state) and moved in list `l` to
// `state`, the game's buffer's state at this point of the list. Null: not made (the caps or the guard: the setup isn't
// culled from here, said once).
ID3D12Resource* cull_make(const std::shared_ptr<CullSetup>& s, uint32_t at, List* l, D3D12_RESOURCE_STATES state) {
    CullBuffer& b = s->bufs[at];
    if (ID3D12Resource* r = b.oursRaw.load(std::memory_order_acquire)) return r;
    if (s->refused.load(std::memory_order_relaxed)) return nullptr;
    AcquireSRWLockExclusive(&fc.lock);
    ID3D12Resource* made = b.oursRaw.load();
    const char* why = nullptr;
    const uint64_t most = fc.test.mostBytes ? fc.test.mostBytes : kCullMostBytes;
    if (!made && device && b.bytes) {
        if (fc.oursBytes + b.bytes > most) {
            why = "focus culling's buffers would pass their cap";
        } else if (!vram_room_for(device.Get(), b.bytes, kVramCull)) {
            why = "the memory guard";
        } else {
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                        0,
                                        b.bytes,
                                        1,
                                        1,
                                        1,
                                        DXGI_FORMAT_UNKNOWN,
                                        {1, 0},
                                        D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            Own own;
            if (SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                          nullptr, IID_PPV_ARGS(&b.ours)))) {
                made = b.ours.Get();
                b.oursVa = made->GetGPUVirtualAddress();
                b.oursBytes = b.bytes;
                fc.oursBytes += b.bytes;
                b.oursRaw.store(made, std::memory_order_release);
                if (state != D3D12_RESOURCE_STATE_COMMON) {
                    D3D12_RESOURCE_BARRIER to{};
                    to.Transition = {made, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, state};
                    barrierOriginal(l, 1, &to);
                }
                logf(
                    "d3d12 multiview: focus cull: setup %u: our %s buffer made (%llu B, moved to 0x%x as the game's "
                    "there; ours in all %llu MB)",
                    s->id, kCullBufNames[at], static_cast<unsigned long long>(b.bytes), static_cast<unsigned>(state),
                    static_cast<unsigned long long>(fc.oursBytes >> 20));
            } else {
                vram_unmade(kVramCull, b.bytes);
                why = "D3D12 refused it";
            }
        }
    }
    if (!made && why && !s->refused.exchange(true)) {
        fc.setupsRefused.fetch_add(1);
        logf(
            "d3d12 multiview: focus cull: setup %u NOT culled (our %s buffer of %llu B not made: %s); its focus "
            "draws read the game's commands",
            s->id, kCullBufNames[at], static_cast<unsigned long long>(b.bytes), why);
    }
    ReleaseSRWLockExclusive(&fc.lock);
    return made;
}

// The state this list's barriers left a game buffer in (-1: not moved in it).
int32_t cull_state(const ListState& s, ID3D12Resource* r) {
    for (const auto& [res, st] : s.cullStates)
        if (res == r) return st;
    return -1;
}
void cull_set_state(ListState& s, ID3D12Resource* r, int32_t st) {
    for (auto& [res, was] : s.cullStates)
        if (res == r) return void(was = st);
    if (s.cullStates.size() < 64) s.cullStates.emplace_back(r, st);
}
// The game's barriers on its culling buffers, recorded on ours right after (one for one; ours made at the first).
void cull_barriers(List* l, ListState& s, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    if (!cull_on() || !fc.followedN.load(std::memory_order_relaxed)) return;
    D3D12_RESOURCE_BARRIER local[8];
    UINT k = 0;
    for (UINT i = 0; i < n; ++i) {
        const D3D12_RESOURCE_BARRIER& x = b[i];
        ID3D12Resource* r = x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? x.Transition.pResource
                            : x.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV      ? x.UAV.pResource
                                                                             : nullptr;
        std::shared_ptr<CullSetup> set;
        uint32_t at = 0;
        if (!cull_find(r, set, at)) continue;
        const bool transition = x.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        if (transition) cull_set_state(s, r, static_cast<int32_t>(x.Transition.StateAfter));
        if (transition)
            cull_trace(s, "barrier: setup %u's %s 0x%x -> 0x%x%s", set->id, kCullBufNames[at],
                       static_cast<unsigned>(x.Transition.StateBefore), static_cast<unsigned>(x.Transition.StateAfter),
                       x.Flags ? " (split)" : "");
        else
            cull_trace(s, "barrier: setup %u's %s UAV", set->id, kCullBufNames[at]);
        // (made at the second half of a split barrier: its first half wasn't ours, so ours goes straight to the end)
        const bool endOnly = transition && (x.Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);
        const bool made = !set->bufs[at].oursRaw.load(std::memory_order_acquire);
        ID3D12Resource* ours = cull_make(set, at, l,
                                         !transition ? D3D12_RESOURCE_STATE_COMMON
                                         : endOnly   ? x.Transition.StateAfter
                                                     : x.Transition.StateBefore);
        if (!ours || (made && endOnly)) continue;
        if (fc.barrierIndex.fetch_add(1, std::memory_order_relaxed) == fc.test.skipBarrier) continue;  // (control)
        D3D12_RESOURCE_BARRIER m = x;
        if (transition)
            m.Transition.pResource = ours;
        else
            m.UAV.pResource = ours;
        local[k++] = m;
        if (k == 8) barrierOriginal(l, k, local), fc.barriers.fetch_add(k), k = 0;
    }
    if (k) barrierOriginal(l, k, local), fc.barriers.fetch_add(k);
}
// A copy into a culling buffer of the game's (its counts' and commands' templates from its upload ring), made into
// ours too (ours made in COMMON at a first copy: a buffer promotes to the copy's state).
using CopyBufferFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
CopyBufferFn copyBufferOriginal;
void cull_copy(List* l, ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src, UINT64 srcOffset, UINT64 bytes,
               bool whole) {
    if (!cull_on()) return;
    std::shared_ptr<CullSetup> set;
    uint32_t at = 0;
    if (!cull_find(dst, set, at)) return;
    if (fc.test.skipCommandCopies && at >= kCullCommands0) return;  // (the tests' control)
    // Within ours (the game's size when it was followed): anything else is dropped, counted, said.
    const uint64_t most = set->bufs[at].bytes;
    bool fits = !whole && dstOffset <= most && bytes <= most - dstOffset;
    if (whole && src) fits = cull_width(src) == most;
    if (!fits) {
        if (fc.dropped.fetch_add(1) < 4)
            logf(
                "d3d12 multiview: focus cull: a copy into setup %u's %s buffer not made into ours (it doesn't fit "
                "our %llu B)",
                set->id, kCullBufNames[at], static_cast<unsigned long long>(most));
        return;
    }
    ID3D12Resource* ours = cull_make(set, at, l, D3D12_RESOURCE_STATE_COMMON);
    cull_trace(state_of(l), "copy: into setup %u's %s %s (+%llu, %llu B)%s", set->id, kCullBufNames[at],
               whole ? "whole" : "region", static_cast<unsigned long long>(dstOffset),
               static_cast<unsigned long long>(bytes), ours ? "" : " NOT into ours (ours not made)");
    if (!ours) return;
    if (at == kCullCounts) {  // (a frame's culling of this setup starts: every dispatch from here made again?)
        set->cullOk.store(true);
        state_of(l).cullSetup = set;
    }
    if (whole)
        copyResourceOriginal(l, ours, src);
    else
        copyBufferOriginal(l, ours, dstOffset, src, srcOffset, bytes);
    fc.copies.fetch_add(1, std::memory_order_relaxed);
}
void STDMETHODCALLTYPE copyBufferHook(List* l, ID3D12Resource* dst, UINT64 dstOffset, ID3D12Resource* src,
                                      UINT64 srcOffset, UINT64 bytes) {
    copyBufferOriginal(l, dst, dstOffset, src, srcOffset, bytes);
    if (ownCalls) return;
    ei_cut(state_of(l), kEiCutWrite);  // (it may write a later ExecuteIndirect's arguments)
    cull_copy(l, dst, dstOffset, src, srcOffset, bytes, false);
}

// The parameter of a root signature that holds `b` (a table of one descriptor, or root constants for the cbuffer).
int cull_param(const RootShape& shape, const cull::Bind& b, bool rootConstants, uint32_t dwords) {
    for (uint32_t p = 0; p < shape.params.size(); ++p) {
        const TableShape& t = shape.params[p];
        if (rootConstants) {
            if (t.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && t.reg == b.reg && t.space == b.space &&
                t.constants >= dwords)
                return static_cast<int>(p);
            continue;
        }
        if (!t.table || t.count != 1) continue;
        for (const TableShape::SrvRange& r : b.uav ? t.uavRanges : t.srvRanges)
            if (r.space == b.space && r.base == b.reg && r.offset == 0) return static_cast<int>(p);
    }
    return -1;
}
// The view a table of one descriptor holds (the game's, as recorded).
bool cull_view(const ListState& s, int param, uint8_t kind, ViewRec& rec) {
    return param >= 0 && s.computeTables[param] && census_descriptor(s.computeTables[param], rec) && rec.kind == kind &&
           rec.resource && !rec.counter;
}

// The focus boxes' remap for the culling: each eye's rows 0/1 of the frame's geometry (no sub-pixel shift).
bool cull_remap(float (&left)[4], float (&right)[4], uint32_t& slot) {
    if (!geometryKnown.load(std::memory_order_acquire) || fc.test.noGeometry) return false;
    Geometry g;
    slot = frameSlot.load(std::memory_order_acquire);
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[slot % kFrames];
    ReleaseSRWLockShared(&geometryLock);
    if (!(g.box > 0)) return false;
    float rows[kRows * 4];
    remap_rows(g, false, rows);
    std::memcpy(left, rows, sizeof(left));
    std::memcpy(right, rows + 4, sizeof(right));
    return true;
}

void cull_sample(List* l, ListState& s, const CullPipe& p, const CullSetup& set, ID3D12Resource* game,
                 ID3D12Resource* ours, uint32_t at);
void cull_unclassified(ListState& s, const RootShape& shape, const char* refuse);
// A submission, in its order (lists, and each list's events in its order): our finalizes into a setup's commands set
// what the GPU will hold there (whole or not); a list whose focus draws read ours must find the last finalize submitted
// for them whole. One that doesn't (the culling's list after it, or not whole) is a violation: that setup isn't culled
// from here, said (the draw it recorded may show one frame's wrong culling).
void cull_submitted(UINT n, ID3D12CommandList* const* cmds) {
    std::vector<std::string> lines;
    const uint64_t tick = GetTickCount64();
    const uint64_t call = cullSubmissions.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t now = frames.load(std::memory_order_relaxed);
    AcquireSRWLockShared(&listLock);
    AcquireSRWLockExclusive(&fc.lock);
    for (UINT i = 0; i < n; ++i) {
        const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
        if (it == lists.end() || !it->second) continue;
        ListState& ls = *it->second;
        if (!ls.cullTrace.empty()) {  // (the traced frame's events of this list, in its order)
            char head[200];
            std::snprintf(head, sizeof(head),
                          "trace: list %p submitted %u of %u in submission %llu (frame %llu): %zu "
                          "event(s)",
                          static_cast<void*>(cmds[i]), i + 1, n, static_cast<unsigned long long>(call),
                          static_cast<unsigned long long>(now), ls.cullTrace.size());
            lines.push_back(head);
            for (size_t k = 0; k < ls.cullTrace.size(); ++k) {
                std::snprintf(head, sizeof(head), "trace: list %p #%zu: ", static_cast<void*>(cmds[i]), k + 1);
                lines.push_back(head + ls.cullTrace[k]);
            }
            ls.cullTrace.clear();
        }
        for (const ListState::CullEvent& e : ls.cullEvents) {
            CullSetup& set = *e.setup;
            if (!(set.firstSaid >> e.kind & 1)) {  // (each kind's first submission, once per setup)
                set.firstSaid |= static_cast<uint8_t>(1u << e.kind);
                char line[300];
                std::snprintf(line, sizeof(line),
                              "setup %u: its first %s submitted: list %p (%u of %u in submission %llu), recorded at "
                              "frame %llu, now %llu",
                              set.id,
                              e.kind == kEvWhole      ? "whole finalize of ours"
                              : e.kind == kEvNotWhole ? "not-whole finalize or write"
                                                      : "focus draw from ours",
                              static_cast<void*>(cmds[i]), i + 1, n, static_cast<unsigned long long>(call),
                              static_cast<unsigned long long>(e.frame), static_cast<unsigned long long>(now));
                lines.push_back(line);
            }
            if (e.kind == kEvWhole) {
                set.submittedWhole[e.slot].store(1);
                set.submittedGeom[e.slot] = e.geom;
                // (suspended: back once whole finalizes were submitted kCullResumeAfter times in a row)
                if (set.suspended.load() && ++set.wholeRun >= kCullResumeAfter) {
                    if (tick - set.resumeWindow > 60000) set.resumeWindow = tick, set.resumes = 0;
                    if (++set.resumes > kCullMostResumes) {
                        if (!set.refused.exchange(true)) fc.setupsRefused.fetch_add(1);
                        lines.push_back("setup " + std::to_string(set.id) + " NOT culled for the session (" +
                                        std::to_string(kCullMostResumes) +
                                        " resumes in a minute: its order violations keep coming)");
                    } else {
                        lines.push_back(
                            "setup " + std::to_string(set.id) + " culled again (" + std::to_string(kCullResumeAfter) +
                            " whole finalizes of ours submitted in a row; resume " + std::to_string(set.resumes) +
                            " of " + std::to_string(kCullMostResumes) + " this minute)");
                    }
                    set.suspended.store(false);
                }
            }
            if (e.kind == kEvNotWhole) {
                set.submittedWhole[e.slot].store(0);
                set.lastNotWhole = e;
                set.lastNotWhole.setup.reset();  // (no cycle: the setup holding itself)
                set.wholeRun = 0;
            }
            // (a focus draw from ours whose focus geometry isn't the one its culling used: a box from another frame)
            if (e.kind == kEvUse && set.submittedWhole[e.slot].load() == 1 && e.geom != UINT32_MAX &&
                set.submittedGeom[e.slot] != UINT32_MAX && e.geom != set.submittedGeom[e.slot])
                cullGeometryMismatch.fetch_add(1, std::memory_order_relaxed);
            if (e.kind == kEvUse && set.submittedWhole[e.slot].load() != 1) {
                cullOrderViolations.fetch_add(1);
                if (set.suspended.exchange(true)) continue;  // (draws recorded before the suspension: counted)
                set.wholeRun = 0;
                const ListState::CullEvent& w = set.lastNotWhole;
                char line[600];
                std::snprintf(line, sizeof(line),
                              "setup %u suspended: list %p (submitted %u of %u in this call) drew from our %s at frame "
                              "%llu, while the last finalize submitted for them %s",
                              set.id, static_cast<void*>(cmds[i]), i + 1, n, e.slot ? "second commands" : "commands",
                              static_cast<unsigned long long>(e.frame),
                              set.submittedWhole[e.slot].load() < 0 ? "was none yet" : "wasn't whole");
                std::string text = line;
                if (set.submittedWhole[e.slot].load() == 0 && !set.violationSaid) {
                    std::snprintf(line, sizeof(line), " (recorded at frame %llu: %s%s%s; pipeline %p)",
                                  static_cast<unsigned long long>(w.frame), w.what ? w.what : "?", w.detail ? ": " : "",
                                  w.detail ? w.detail : "", w.by);
                    text += line;
                }
                set.violationSaid = true;
                lines.push_back(text + "; its focus draws read the game's commands until " +
                                std::to_string(kCullResumeAfter) + " whole finalizes of ours are submitted in a row");
            }
        }
    }
    ReleaseSRWLockExclusive(&fc.lock);
    ReleaseSRWLockShared(&listLock);
    for (const std::string& line : lines) logf("d3d12 multiview: focus cull: %s", line.c_str());
}

// Our stats (the largest game stats buffer's size; always UNORDERED_ACCESS: no barrier of the game's moves it).
ID3D12Resource* cull_stats(ID3D12Resource* game) {
    const uint64_t w = cull_width(game);
    AcquireSRWLockExclusive(&fc.lock);
    if ((!fc.stats || fc.statsBytes < w) && w && vram_room_for(device.Get(), w, kVramCull)) {
        cull_bury(fc.stats, fc.statsBytes);
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                               0,
                               w,
                               1,
                               1,
                               1,
                               DXGI_FORMAT_UNKNOWN,
                               {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        Own own;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&fc.stats)))) {
            fc.stats.Reset();
            vram_unmade(kVramCull, w);
        } else {
            fc.oursBytes += w;
        }
        fc.statsBytes = fc.stats ? w : 0;
    }
    ID3D12Resource* os = fc.stats.Get();
    ReleaseSRWLockExclusive(&fc.lock);
    return os;
}

// Our view `kind` (1 SRV, 2 UAV) of `ours`, as the game's `rec` describes its own, for this dispatch: in a fixed slot of
// `heap` (written once, shared by every dispatch with the same view) when it has them, else in a ring slot of this
// list's. False: neither (the fixed slots taken and the ring full).
bool cull_view_slot(ListState& s, const std::shared_ptr<HeapRec>& heap, ID3D12Resource* ours, uint8_t kind,
                    const ViewRec& rec, UINT64& gpu) {
    const auto write = [&](SIZE_T cpu) {
        Own own;
        if (kind == 1)
            srvOriginal(device.Get(), ours, rec.hasDesc ? &rec.srv : nullptr, {cpu});
        else
            uavOriginal(device.Get(), ours, nullptr, rec.hasDesc ? &rec.uav : nullptr, {cpu});
    };
    if (heap->cullN && !fc.test.ringSlots) {
        FocusCull::FixedView want;
        want.ours = ours;
        want.kind = kind;
        want.hasDesc = rec.hasDesc;
        if (rec.hasDesc)
            std::memcpy(want.desc, kind == 1 ? static_cast<const void*>(&rec.srv) : &rec.uav,
                        kind == 1 ? sizeof(rec.srv) : sizeof(rec.uav));
        const uint64_t now = frames.load(std::memory_order_relaxed);
        AcquireSRWLockExclusive(&fc.lock);
        uint64_t taken = 0;  // (this heap's fixed slots in use: live, or let go and maybe still read)
        const FocusCull::FixedView* hit = nullptr;
        for (auto it = fc.fixedViews.begin(); it != fc.fixedViews.end();) {
            const std::shared_ptr<HeapRec> h = it->heap.lock();
            if (!h || (!it->live && it->freeAfter <= now)) {
                it = fc.fixedViews.erase(it);
                continue;
            }
            if (h == heap) {
                taken |= 1ull << (it->slot - heap->cullAt);
                if (it->live && it->ours == ours && it->kind == kind && it->hasDesc == want.hasDesc &&
                    !std::memcmp(it->desc, want.desc, sizeof(want.desc)))
                    hit = &*it;
            }
            ++it;
        }
        uint32_t slot = UINT32_MAX;
        if (hit) {
            slot = hit->slot;
        } else {
            for (uint32_t i = 0; i < heap->cullN && i < 64 && slot == UINT32_MAX; ++i)
                if (!(taken >> i & 1)) slot = heap->cullAt + i;
            if (slot != UINT32_MAX) {
                want.heap = heap;
                want.live = true;
                want.slot = slot;
                write(heap->cpu + static_cast<SIZE_T>(slot) * heap->step);
                fc.fixedViews.push_back(want);
            }
        }
        ReleaseSRWLockExclusive(&fc.lock);
        if (slot != UINT32_MAX) {
            gpu = heap->gpu + static_cast<UINT64>(slot) * heap->step;
            fc.fixedHits.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        static std::atomic<bool> fullSaid{false};
        if (!fullSaid.exchange(true))
            logf(
                "d3d12 multiview: focus cull: the %u fixed slots of a heap all hold views of ours: further views in "
                "ring slots each dispatch",
                heap->cullN);
    }
    uint32_t at = 0;
    if (!ring_take(s, heap, 1, at)) return false;
    write(heap->cpu + static_cast<SIZE_T>(heap->count + at) * heap->step);
    gpu = heap->gpu + static_cast<UINT64>(heap->count + at) * heap->step;
    fc.ringViews.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// A setup not culled from here (its focus draws read the game's commands), said once.
void cull_refuse(const std::shared_ptr<CullSetup>& set, const std::string& why) {
    if (!set->refused.exchange(true)) fc.setupsRefused.fetch_add(1);
    AcquireSRWLockExclusive(&fc.lock);
    const bool say = !set->refusedSaid;
    set->refusedSaid = true;
    ReleaseSRWLockExclusive(&fc.lock);
    if (say)
        logf("d3d12 multiview: focus cull: setup %u NOT culled (%s); its focus draws read the game's commands", set->id,
             why.c_str());
}

// A write to a followed buffer that ours can't follow (another pipeline's dispatch, a UAV clear, an immediate write):
// counts, the setup's culling since its counts' copy isn't whole; instances or commands, our last finalize into them
// isn't (the focus draws read the game's until our next whole one).
void cull_written(ListState& s, const std::shared_ptr<CullSetup>& set, uint32_t at, const char* what, const void* by,
                  int kind) {
    cull_trace(s, "write: setup %u's %s by %s (pipeline %p, CS %016llx)", set->id, kCullBufNames[at], what, by,
               by ? cs_hash(by) : 0ull);
    bool was = false;
    if (at == kCullCounts) {
        was = set->cullOk.exchange(false);
        set->notWholeWhy = what;
    }
    for (uint8_t slot = 0; slot < 2; ++slot) {
        if (at >= kCullCommands0 && slot != at - kCullCommands0) continue;
        if (at == kCullCounts) continue;
        cull_event(s, set, slot, kEvNotWhole, what, nullptr, by);
        was = set->recordedWhole[slot].exchange(0) == 1 || was;
    }
    static std::atomic<int> staleSaid[3] = {};  // (a pipeline's, a UAV clear's, an immediate write's: 8 each)
    if (was && staleSaid[kind].fetch_add(1) < 8) {
        char who[80] = "";
        if (by) std::snprintf(who, sizeof(who), " (pipeline %p, CS %016llx)", by, cs_hash(by));
        logf("d3d12 multiview: focus cull: %s%s writes setup %u's %s buffer: %s", what, who, set->id, kCullBufNames[at],
             at == kCullCounts ? "the finalize after it isn't whole"
                               : "the focus draws read the game's commands until our next whole finalize");
    }
}

// After the game's dispatch: the culling or its finalize again into ours.
void cull_after_dispatch(List* l, ListState& s, UINT x, UINT y, UINT z) {
    if (!cull_on() || !s.gamePso || !s.computeRoot || s.renderPass) return;
    std::shared_ptr<const CullPipe> p = cull_pipe(s.gamePso);
    // (its reflection not read yet: now, so neither a culling nor a pass that can't write a buffer is misjudged)
    if (!p && !cull_uavs(s.gamePso) && cull_reflect_now(s.gamePso)) p = cull_pipe(s.gamePso);
    const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
    if (!p) {  // (a dispatch of another pipeline writing a followed buffer: ours are stale for it)
        if (shape && fc.followedN.load(std::memory_order_relaxed)) cull_unclassified(s, *shape, nullptr);
        return;
    }
    // (stage 3: a culling dispatch not made again leaves this frame's culling of the list's setup incomplete; a
    // finalize not made again, its commands stale: the focus draws then read the game's)
    cullSkipped = false;
    std::shared_ptr<CullSetup> setup;  // (once known: the dispatch's own)
    struct Outcome {
        ListState& s;
        std::shared_ptr<CullSetup>& setup;
        bool finalize;
        UINT x, y, z;
        const void* pso;
        ~Outcome() {
            if (!cullSkipped) return;
            const std::shared_ptr<CullSetup>& of = setup ? setup : s.cullSetup;
            cull_trace(s, "%s: setup %u, CS %016llx, %ux%ux%u groups: NOT made again (%s)",
                       finalize ? "finalize" : "culling dispatch", of ? of->id : 0u, cs_hash(pso), x, y, z,
                       cullSkipWhy ? cullSkipWhy : "?");
            if (!of) return;
            if (!finalize) of->cullOk.store(false), of->notWholeWhy = cullSkipWhy;
            if (finalize)  // (the game's finalize ran into commands of this setup that ours now differ from)
                for (uint8_t k = 0; k < 2; ++k) {
                    of->recordedWhole[k].store(0);
                    cull_event(s, of, k, kEvNotWhole, "its finalize not made again", cullSkipWhy, pso);
                }
        }
    } outcome{s, setup, p->finalize, x, y, z, s.gamePso};
    if (!shape) return cull_skip("its root signature's shape not recorded");
    // (our views go into the heap of the table they replace)
    const auto heap_of = [&](int param) {
        UINT index = 0;
        return param >= 0 && s.computeTables[param] ? heap_at_gpu(s.computeTables[param], index)
                                                    : std::shared_ptr<HeapRec>();
    };
    if (!p->finalize) {
        const cull::CullShape& c = p->cull;
        const uint32_t n = c.cbBytes / 4;
        const int pc = cull_param(*shape, c.cb, true, n);
        const int pi = cull_param(*shape, c.instances, false, 0), pn = cull_param(*shape, c.counts, false, 0),
                  ps = cull_param(*shape, c.stats, false, 0);
        if (pc < 0 || pi < 0 || pn < 0 || ps < 0)
            return cull_skip("its constants or UAVs aren't root constants and tables of one descriptor");
        const std::shared_ptr<HeapRec> heap = heap_of(pi);
        if (!heap || !heap->tail || heap != heap_of(pn) || heap != heap_of(ps))
            return cull_skip("its UAV tables aren't in one heap with our tail");
        const uint64_t all = n >= 64 ? ~0ull : (1ull << n) - 1;
        if (!s.consts || (s.constSet[pc] & all) != all) return cull_skip("not all of its constants set in this list");
        const uint32_t* game = &s.consts[pc * 64];
        const bool dual = cull::dual_of(game, c);
        ViewRec ri, rn, rs;
        if (!cull_view(s, pi, 2, ri) || !cull_view(s, pn, 2, rn) || !cull_view(s, ps, 2, rs))
            return cull_skip("a UAV of it not recorded (or with a counter)");
        setup = cull_setup_of(ri.resource, rn.resource, dual, c.hiZ);
        if (!setup) return;
        if (setup->refused.load()) return cull_skip("its setup isn't culled (the caps, or Hi-Z with two frustums)");
        if (fc.test.skipCulling) return cull_skip("the tests' control: the culling not made again");
        ID3D12Resource* oi = setup->bufs[kCullInstances].oursRaw.load(std::memory_order_acquire);
        ID3D12Resource* on = setup->bufs[kCullCounts].oursRaw.load(std::memory_order_acquire);
        if (!oi || !on)
            return cull_skip("our buffers not made yet (the game's next barrier or copy on them makes them)");
        ID3D12Resource* os = cull_stats(rs.resource);
        if (!os) return cull_skip("our stats buffer not made");
        float left[4] = {}, right[4] = {};
        uint32_t geom = UINT32_MAX;
        // (no focus geometry yet: the eyes' own frustums, a superset of the focus boxes', so the culling stays whole)
        const bool eyes = dual && !cull_remap(left, right, geom);
        if (eyes && fc.test.noGeometryFallback) return cull_skip("no focus geometry yet");
        if (eyes && fc.eyesFrustums.fetch_add(1) == 0)
            logf(
                "d3d12 multiview: focus cull: a dual-frustum culling before any focus geometry (setup %u): made again "
                "with the eyes' frustums (whole; its focus draws read the eyes' culling, a superset of theirs)",
                setup->id);
        UINT64 gi = 0, gn = 0, gs = 0;
        if (!cull_view_slot(s, heap, oi, 2, ri, gi) || !cull_view_slot(s, heap, on, 2, rn, gn) ||
            !cull_view_slot(s, heap, os, 2, rs, gs))
            return cull_skip("our heap tail is full (slots in flight)");
        uint32_t mine[64] = {};
        const float margin = fc.test.margin > 0 ? fc.test.margin : opts.focusCullMarginPercent / 100.0f;
        const bool identity = focusCullProofMode.load(std::memory_order_relaxed) == 1;
        if (dual)
            cull::cull_constants(game, n, c, left, right, margin, identity || eyes, mine);
        else
            std::memcpy(mine, game, n * 4);
        if (fc.test.constants && fc.test.constants < n)  // (the tests' control: the rest left 0, the replay's bug)
            std::memset(mine + fc.test.constants, 0, (n - fc.test.constants) * 4);
        Own own;
        computeConstsOriginal(l, static_cast<UINT>(pc), n, mine, 0);
        computeTableOriginal(l, static_cast<UINT>(pi), {gi});
        computeTableOriginal(l, static_cast<UINT>(pn), {gn});
        computeTableOriginal(l, static_cast<UINT>(ps), {gs});
        dispatchOriginal(l, x, y, z);
        computeConstsOriginal(l, static_cast<UINT>(pc), n, game, 0);  // (the game's bindings back)
        computeTableOriginal(l, static_cast<UINT>(pi), {s.computeTables[pi]});
        computeTableOriginal(l, static_cast<UINT>(pn), {s.computeTables[pn]});
        computeTableOriginal(l, static_cast<UINT>(ps), {s.computeTables[ps]});
        if (dual && !eyes) setup->cullGeom.store(geom, std::memory_order_relaxed);
        fc.dispatches.fetch_add(1, std::memory_order_relaxed);
        if (dual) fc.dual.fetch_add(1, std::memory_order_relaxed);
        cull_trace(s, "culling dispatch: setup %u, CS %016llx, %ux%ux%u groups, %s: made again%s", setup->id,
                   cs_hash(s.gamePso), x, y, z, dual ? "two frustums" : "one frustum",
                   eyes ? " (the eyes' frustums: no focus geometry)" : "");
        static std::atomic<bool> firstSaid{false};
        if (dual && !eyes && !firstSaid.exchange(true))
            logf(
                "d3d12 multiview: focus cull: the first dual-frustum culling made again (setup %u, %ux%ux%u groups; "
                "%s, margin x%.2f; left remap %.3f %.3f %.3f %.3f, right %.3f %.3f %.3f %.3f)",
                setup->id, x, y, z,
                identity ? "frustums as the game's (proof 1)" : "frustums remapped to the focus boxes", margin, left[0],
                left[1], left[2], left[3], right[0], right[1], right[2], right[3]);
        return;
    }
    const cull::FinalizeShape& f = p->fin;
    const int pn = cull_param(*shape, f.counts, false, 0), pm = cull_param(*shape, f.commands, false, 0);
    if (pn < 0 || pm < 0) return cull_skip("the finalize's counts or commands aren't tables of one descriptor");
    const std::shared_ptr<HeapRec> heap = heap_of(pm);
    if (!heap || !heap->tail || heap != heap_of(pn)) return cull_skip("its tables aren't in one heap with our tail");
    ViewRec rn, rm;
    if (!cull_view(s, pn, 1, rn) || !cull_view(s, pm, 2, rm)) return cull_skip("a view of the finalize not recorded");
    uint32_t countsAt = 0;
    if (!cull_find(rn.resource, setup, countsAt) || countsAt != kCullCounts)
        return setup = nullptr, cull_skip("a finalize reading counts no culling of a setup wrote");
    setup->lastFrame.store(frames.load(std::memory_order_relaxed));
    if (setup->refused.load()) return cull_skip("its setup isn't culled (the caps, or Hi-Z with two frustums)");
    const uint64_t wm = cull_width(rm.resource);
    uint32_t which = kCullCommands0;
    {
        AcquireSRWLockExclusive(&fc.lock);
        if (setup->bufs[kCullCommands0].game && setup->bufs[kCullCommands0].game != rm.resource) which = kCullCommands1;
        const bool third = which == kCullCommands1 && setup->bufs[kCullCommands1].game &&
                           setup->bufs[kCullCommands1].game != rm.resource;
        const bool ok = !third && wm && cull_follow(setup, which, rm.resource, wm);
        ReleaseSRWLockExclusive(&fc.lock);
        if (third) return cull_skip("a third commands buffer of one setup (two are followed)");
        if (!ok) return cull_skip("a commands buffer another setup follows, or not a buffer");
    }
    ID3D12Resource* on = setup->bufs[kCullCounts].oursRaw.load(std::memory_order_acquire);
    ID3D12Resource* om = setup->bufs[which].oursRaw.load(std::memory_order_acquire);
    if (!on || !om) return cull_skip("our buffers not made yet (the game's next barrier or copy on them makes them)");
    UINT64 gn = 0, gm = 0;
    if (!cull_view_slot(s, heap, on, 1, rn, gn) || !cull_view_slot(s, heap, om, 2, rm, gm))
        return cull_skip("our heap tail is full (slots in flight)");
    {
        Own own;
        computeTableOriginal(l, static_cast<UINT>(pn), {gn});
        computeTableOriginal(l, static_cast<UINT>(pm), {gm});
        dispatchOriginal(l, x, y, z);
        computeTableOriginal(l, static_cast<UINT>(pn), {s.computeTables[pn]});
        computeTableOriginal(l, static_cast<UINT>(pm), {s.computeTables[pm]});
    }
    fc.finalizes.fetch_add(1, std::memory_order_relaxed);
    // (stage 3: whole when every culling of the setup since its counts' copy was made again; checked again in
    // submission order)
    const bool whole = setup->cullOk.load();
    const uint8_t slot = static_cast<uint8_t>(which - kCullCommands0);
    setup->recordedWhole[slot].store(whole ? 1 : 0);
    cull_event(s, setup, slot, whole ? kEvWhole : kEvNotWhole,
               whole ? nullptr : "a culling dispatch of it since its counts' copy not made again (or none copied)",
               whole ? nullptr : setup->notWholeWhy, s.gamePso, setup->cullGeom.load(std::memory_order_relaxed));
    cull_trace(s, "finalize: setup %u's %s, CS %016llx, %ux%ux%u groups: made again, %s%s%s", setup->id,
               kCullBufNames[which], cs_hash(s.gamePso), x, y, z, whole ? "whole" : "NOT whole (",
               whole ? "" : (setup->notWholeWhy ? setup->notWholeWhy : "no counts' copy seen"), whole ? "" : ")");
    cull_sample(l, s, *p, *setup, rm.resource, om, which);
    cullSkipped = false;  // (a sample not taken isn't a dispatch left out)
}

// A dispatch (direct, or indirect: cull_indirect) of a pipeline that isn't the culling or its finalize, that may write
// followed buffers: its buffer UAVs by its reflection (a table's, a bindless range's first few; no reflection: every
// UAV), or a root UAV by address. Ours are stale for what it writes (cull_written). A culling-chain pipeline (UAVs
// named as the chain's: ACE's GPU actor culling), or `refuse` given: the setups it writes aren't culled at all.
void cull_unclassified(ListState& s, const RootShape& shape, const char* refuse) {
    const std::shared_ptr<const FocusCull::Uavs> uavs = cull_uavs(s.gamePso);
    std::string chainWhy;
    if (!refuse && uavs && !uavs->chain.empty()) {
        char line[160];
        std::snprintf(line, sizeof(line), "pipeline %p (CS %016llx; not the culling or its finalize) writes it with ",
                      s.gamePso, static_cast<unsigned long long>(uavs->hash));
        chainWhy = line + ("the culling chain's UAVs " + uavs->chain + ": ours can't follow that");
        refuse = chainWhy.c_str();
    }
    const auto hit = [&](ID3D12Resource* r) {
        std::shared_ptr<CullSetup> set;
        uint32_t at = 0;
        if (!cull_find(r, set, at)) return;
        if (refuse) {
            cull_trace(s, "refused: setup %u's %s (%s)", set->id, kCullBufNames[at], refuse);
            return cull_refuse(set, std::string(refuse) + "; its " + kCullBufNames[at] + " buffer");
        }
        cull_written(s, set, at, "another pipeline (not the culling's)", s.gamePso, 0);
    };
    for (uint32_t p = 0; p < shape.params.size() && p < 64; ++p) {
        const TableShape& t = shape.params[p];
        if (t.rootUav && s.computeVa[p]) {  // (a root UAV: by address, against every followed buffer)
            std::vector<ID3D12Resource*> hits;
            AcquireSRWLockShared(&fc.lock);
            for (const auto& [r, f] : fc.followed) {
                const CullBuffer& b = f.setup->bufs[f.at];
                if (s.computeVa[p] >= b.gameVa && s.computeVa[p] < b.gameVa + b.bytes) hits.push_back(r);
            }
            ReleaseSRWLockShared(&fc.lock);
            for (ID3D12Resource* r : hits) hit(r);
            continue;
        }
        if (!t.table || !s.computeTables[p]) continue;
        for (const TableShape::SrvRange& r : t.uavRanges) {
            const uint32_t k = std::min<uint32_t>(r.count, 16);  // (a bindless range: its first few)
            for (uint32_t d = 0; d < k; ++d) {
                // (a register the shader declares only as a texture UAV, as ACE's bindless post passes do, can't
                // write a buffer: by its reflection; a shader without one is taken as possibly writing)
                if (uavs && !fc.test.allUavs && !cull::buffer_uav_at(uavs->uavs, r.space, r.base + d)) continue;
                ViewRec rec;
                const UINT64 step = viewStep.load(std::memory_order_relaxed);
                if (census_descriptor(s.computeTables[p] + (r.offset + d) * step, rec) && rec.resource)
                    hit(rec.resource);
            }
        }
    }
}
// An ExecuteIndirect while a compute pipeline is bound (a dispatch on the GPU's own group counts): the culling or its
// finalize can't be made again for it (its setups aren't culled); another pipeline, as a direct dispatch of it.
void cull_indirect(ListState& s) {
    if (!cull_on() || !s.gamePso || !s.computeRoot || !fc.followedN.load(std::memory_order_relaxed)) return;
    std::shared_ptr<const CullPipe> p = cull_pipe(s.gamePso);
    if (!p && !cull_uavs(s.gamePso) && cull_reflect_now(s.gamePso)) p = cull_pipe(s.gamePso);
    if (!p && !cull_uavs(s.gamePso)) return;  // (a graphics pipeline: a draw)
    const std::shared_ptr<const RootShape> shape = shape_of(s.computeRoot);
    if (!shape) return;
    cull_unclassified(s, *shape,
                      p ? (p->finalize ? "an indirect dispatch of the culling's finalize: ours can't run it again"
                                       : "an indirect dispatch of the culling: ours can't run it again")
                        : nullptr);
}
// A UAV clear or an immediate write into a followed buffer: ours can't follow it (cull_written).
void cull_clear(ListState& s, ID3D12Resource* r, const char* what) {
    if (!cull_on() || !r) return;
    std::shared_ptr<CullSetup> set;
    uint32_t at = 0;
    if (cull_find(r, set, at)) cull_written(s, set, at, what, nullptr, 1);
}
void cull_immediate(ListState& s, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!cull_on() || !fc.followedN.load(std::memory_order_relaxed)) return;
    std::shared_ptr<CullSetup> set;
    uint32_t at = 0;
    AcquireSRWLockShared(&fc.lock);
    for (const auto& [r, f] : fc.followed) {
        const CullBuffer& b = f.setup->bufs[f.at];
        if (va >= b.gameVa && va < b.gameVa + b.bytes) set = f.setup, at = f.at;
    }
    ReleaseSRWLockShared(&fc.lock);
    if (set) cull_written(s, set, at, "an immediate write (WriteBufferImmediate)", nullptr, 2);
}

// Stage 3: a split ExecuteIndirect's focus call from our culled commands: the same offset in our commands buffer (its
// counts from our culling for the focus boxes), the per-instance vertex buffers bound at the game's visible instances
// of the same setup moved to ours (the same offsets: the commands' StartInstanceLocation), put back after. False: the
// game's call is made instead, counted by why (CullLeft).
const char* const kLeftNames[kLefts] = {"ours missing (or the list's events full)",
                                        "no finalize of ours recorded",
                                        "our last recorded finalize not whole",
                                        "no vertex buffer at its visible instances",
                                        "setup not culled",
                                        "setup suspended",
                                        "no finalize of ours submitted yet",
                                        "our last submitted finalize not whole",
                                        "not a culling's commands",
                                        "focus culling off",
                                        "the focus call not made"};
bool cull_focus_ei(List* l, ListState& s, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args, UINT64 argOffset,
                   ID3D12Resource* count, UINT64 countOffset) {
    std::shared_ptr<CullSetup> set;
    uint32_t at = 0;
    // (the first focus draw of each commands buffer in this list, traced with its decision)
    const auto traced = [&](const char* how) {
        if (!set || !cull_tracing()) return;
        const std::pair<const void*, uint8_t> key{set.get(), static_cast<uint8_t>(at)};
        for (const auto& k : s.cullTraceEi)
            if (k == key) return;
        s.cullTraceEi.push_back(key);
        cull_trace(s, "first focus ExecuteIndirect on setup %u's %s at +%llu: %s", set->id, kCullBufNames[at],
                   static_cast<unsigned long long>(argOffset), how);
    };
    const auto left = [&](int why) {
        cullDrawsLeft[why].fetch_add(1, std::memory_order_relaxed);
        if (why == kLeftNotCulled) fc.notCulled.fetch_add(1, std::memory_order_relaxed);
        traced(kLeftNames[why]);
        return false;
    };
    if (!cull_on()) return left(kLeftOff);
    if (!cull_find(args, set, at) || at < kCullCommands0) return set = nullptr, left(kLeftNotCulling);
    if (set->refused.load(std::memory_order_relaxed)) return left(kLeftNotCulled);
    set->lastFrame.store(frames.load(std::memory_order_relaxed));
    // (addresses cached when followed and made: a buffer the game let go is never asked for its address here)
    AcquireSRWLockShared(&fc.lock);
    ID3D12Resource* commands = set->bufs[at].oursRaw.load(std::memory_order_acquire);
    const bool instancesReady = set->bufs[kCullInstances].oursRaw.load(std::memory_order_acquire) != nullptr;
    const D3D12_GPU_VIRTUAL_ADDRESS from = set->bufs[kCullInstances].gameVa, to = set->bufs[kCullInstances].oursVa;
    const uint64_t bytes = set->bufs[kCullInstances].bytes;
    ReleaseSRWLockShared(&fc.lock);
    const uint8_t slot = static_cast<uint8_t>(at - kCullCommands0);
    if (!commands || !instancesReady || !from || !to || s.cullEvents.size() >= kCullMostEvents)
        return left(kLeftMissing);
    if (set->suspended.load(std::memory_order_relaxed)) return left(kLeftSuspended);
    if (const int whole = set->recordedWhole[slot].load(std::memory_order_acquire); whole != 1)
        return left(whole < 0 ? kLeftNoFinalize : kLeftIncomplete);
    // (never before a whole finalize of ours was submitted for them: a list recorded now may go first)
    if (const int whole = set->submittedWhole[slot].load(std::memory_order_acquire);
        !fc.test.recordedOnly && whole != 1)
        return left(whole < 0 ? kLeftNotSubmitted : kLeftSubmittedNotWhole);
    uint32_t moved = 0;
    for (uint32_t i = 0; i < 16; ++i)
        if ((s.vbMask >> i & 1) && s.vbs[i].BufferLocation >= from && s.vbs[i].BufferLocation < from + bytes)
            moved |= 1u << i;
    if (!moved) return left(kLeftNoVb);
    Own own;
    for (uint32_t i = 0; i < 16; ++i)
        if (moved >> i & 1) {
            D3D12_VERTEX_BUFFER_VIEW v = s.vbs[i];
            v.BufferLocation = to + (v.BufferLocation - from);
            l->IASetVertexBuffers(i, 1, &v);
        }
    indirectOriginal(l, sig, max, commands, argOffset, count, countOffset);
    for (uint32_t i = 0; i < 16; ++i)
        if (moved >> i & 1) l->IASetVertexBuffers(i, 1, &s.vbs[i]);
    // (checked at its submission: a whole finalize submitted before it, culled with this draw's focus geometry)
    cull_event(s, set, slot, kEvUse, nullptr, nullptr, nullptr, s.focusSlot);
    traced("from our culled commands");
    static std::atomic<bool> firstSaid{false};
    if (!firstSaid.exchange(true))
        logf(
            "d3d12 multiview: focus cull: the first focus ExecuteIndirect drawn from our culled commands (setup %u's "
            "%s at +%llu; vertex buffer slot(s) 0x%x moved from the game's visible instances to ours)",
            set->id, kCullBufNames[at], static_cast<unsigned long long>(argOffset), moved);
    splitCulled.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// A sampled readback of the game's commands and ours (the proofs and the per-second line): both from
// UNORDERED_ACCESS (the state their finalize wrote them in, as this list's barriers say) and back.
void cull_sample(List* l, ListState& s, const CullPipe& p, const CullSetup& set, ID3D12Resource* game,
                 ID3D12Resource* ours, uint32_t at) {
    const uint64_t now = GetTickCount64();
    if (!fc.test.sampleEach && now - fc.lastSampleTick < 1000) return;
    if (cull_state(s, game) != static_cast<int32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
        return cull_skip("the commands' state in this list isn't known as UNORDERED_ACCESS (no sample)");
    AcquireSRWLockExclusive(&fc.lock);
    CullSample* slot = nullptr;
    for (uint32_t k = 0; k < kCullSamples && !slot; ++k) {
        CullSample& c = fc.sample[(fc.sampleNext + k) % kCullSamples];
        if (!c.pending) slot = &c, fc.sampleNext = (fc.sampleNext + k + 1) % kCullSamples;
    }
    if (slot && !slot->readback) {
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                    0,
                                    2 * kCullSampleBytes,
                                    1,
                                    1,
                                    1,
                                    DXGI_FORMAT_UNKNOWN,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                    D3D12_RESOURCE_FLAG_NONE};
        Own own;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&slot->readback))))
            slot = nullptr;
    }
    if (!slot) {
        ReleaseSRWLockExclusive(&fc.lock);
        return;
    }
    const uint64_t bytes = std::min<uint64_t>(set.bufs[at].bytes, kCullSampleBytes);
    slot->pending = true;
    slot->frame = frames.load();
    slot->bytes = bytes;
    slot->stride = p.fin.stride;
    slot->at = p.fin.instanceCount;
    slot->setup = set.id;
    slot->identity = focusCullProofMode.load() == 1;
    ID3D12Resource* rb = slot->readback.Get();
    fc.lastSampleTick = now;
    ReleaseSRWLockExclusive(&fc.lock);
    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Transition = {game, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[1].Transition = {ours, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    Own own;
    barrierOriginal(l, 2, b);
    copyBufferOriginal(l, rb, 0, game, 0, bytes);
    copyBufferOriginal(l, rb, kCullSampleBytes, ours, 0, bytes);
    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    barrierOriginal(l, 2, b);
}
// The samples whose lists have run (`all`: every pending one, the tests after the GPU is idle): compared, logged.
void cull_read(bool all) {
    const uint64_t now = frames.load();
    AcquireSRWLockExclusive(&fc.lock);
    for (CullSample& c : fc.sample) {
        if (!c.pending || (!all && c.frame + kRingFrames > now)) continue;
        c.pending = false;
        void* p = nullptr;
        const D3D12_RANGE range{0, static_cast<SIZE_T>(2 * kCullSampleBytes)};
        if (FAILED(c.readback->Map(0, &range, &p)) || !p) continue;
        const auto* bytes = static_cast<const uint8_t*>(p);
        const cull::Compare cmp = cull::compare(bytes, bytes + kCullSampleBytes, c.bytes, c.stride, c.at);
        fc.lastGame.clear();
        fc.lastOurs.clear();
        for (uint64_t o = 0; c.stride && o + c.stride <= c.bytes; o += c.stride) {
            uint32_t g = 0, m = 0;
            std::memcpy(&g, bytes + o + c.at, 4);
            std::memcpy(&m, bytes + kCullSampleBytes + o + c.at, 4);
            fc.lastGame.push_back(g);
            fc.lastOurs.push_back(m);
        }
        const D3D12_RANGE none{0, 0};
        c.readback->Unmap(0, &none);
        fc.last = cmp;
        const uint64_t k = fc.samples.fetch_add(1);
        const uint32_t proof = focusCullProofMode.load();
        if (!proof) continue;
        const bool pass = c.identity ? cull::identity_pass(cmp) : cull::focus_pass(cmp);
        (pass ? fc.proofPass : fc.proofCheck).fetch_add(1);
        if (k < 8 || k % 10 == 0 || !pass)
            logf(
                "d3d12 multiview: focus cull proof %s: setup %u commands=%u equal=%u greater=%u culled=%u instances "
                "ours=%llu game=%llu first_differ=%d -> %s",
                c.identity ? "identity" : "focus", c.setup, cmp.commands, cmp.equal, cmp.greater, cmp.culled,
                static_cast<unsigned long long>(cmp.ourInstances), static_cast<unsigned long long>(cmp.gameInstances),
                cmp.firstDiffer,
                pass         ? "PASS"
                : c.identity ? "CHECK (with the game's frustums our commands must equal the game's byte for byte)"
                             : "CHECK (a focus command holds more instances than the eyes')");
    }
    ReleaseSRWLockExclusive(&fc.lock);
}
// Each second: what focus culling did, and its last sample.
void cull_second() {
    if (!focusCullMode.load()) return;
    {  // the split (both modes): stereo draws and ExecuteIndirects split, culled (stage 3), left to the eyes
        static uint64_t lastSplit[4] = {};
        const uint64_t nowSplit[4] = {splitDraws.load(), splitIndirect.load(), splitCulled.load(), splitBlocked.load()};
        uint64_t ds[4];
        for (int i = 0; i < 4; ++i) ds[i] = nowSplit[i] - lastSplit[i], lastSplit[i] = nowSplit[i];
        static uint64_t lastLeft[kLefts] = {}, lastViolations = 0;
        uint64_t dl[kLefts];
        for (int i = 0; i < kLefts; ++i) {
            const uint64_t v = cullDrawsLeft[i].load();
            dl[i] = v - lastLeft[i], lastLeft[i] = v;
        }
        const uint64_t violations = cullOrderViolations.load(), dv = violations - lastViolations;
        lastViolations = violations;
        static uint64_t lastMismatch = 0;
        const uint64_t mismatch = cullGeometryMismatch.load(), dm = mismatch - lastMismatch;
        lastMismatch = mismatch;
        // (every split ExecuteIndirect is drawn from ours or counted by why: "unaccounted" 0 when the split is whole)
        uint64_t sum = ds[2];
        std::string why;
        for (int i = 0; i < kLefts; ++i) {
            sum += dl[i];
            why += (i ? ", " : "") + std::to_string(dl[i]) + " " + kLeftNames[i];
        }
        // (left to the eyes, and drawn with the eye masks, each by cause)
        static uint64_t lastFlag = 0, lastNoTable = 0, lastBy[kMaskOffs] = {};
        const uint64_t flag = splitBlockedFlag.load(), noTable = splitBlockedNoTable.load();
        std::string masks;
        uint64_t masksAll = 0;
        for (int i = 0; i < kMaskOffs; ++i) {
            const uint64_t v = splitEyeMasksBy[i].load(), d = v - lastBy[i];
            lastBy[i] = v;
            masksAll += d;
            masks += (i ? ", " : "") + std::to_string(d) + " " + kMaskOffNames[i];
        }
        char left[160];
        std::snprintf(left, sizeof(left), "%llu focus-flag twin not ready, %llu no mask table bound",
                      static_cast<unsigned long long>(flag - lastFlag),
                      static_cast<unsigned long long>(noTable - lastNoTable));
        lastFlag = flag;
        lastNoTable = noTable;
        logf(
            "d3d12 multiview: focus cull split %s: last second %llu stereo draws + %llu ExecuteIndirects split (eyes "
            "by the game's pipeline, focus views by its flag twin), %llu of those from our culled commands, %llu left "
            "to the eyes (%s), %llu with the focus views reading the eye masks (%s); flag twins %llu made, %llu "
            "refused; of the split ExecuteIndirects drawn from "
            "the game's commands: %s; %llu unaccounted; %llu order violation(s) at submission; %llu focus draw(s) "
            "from ours with another frame's focus geometry than their culling's",
            splitOff.load() ? "OFF" : "on", static_cast<unsigned long long>(ds[0]),
            static_cast<unsigned long long>(ds[1]), static_cast<unsigned long long>(ds[2]),
            static_cast<unsigned long long>(ds[3]), left, static_cast<unsigned long long>(masksAll), masks.c_str(),
            static_cast<unsigned long long>(flagTwinsMade.load()),
            static_cast<unsigned long long>(flagTwinsRefused.load()), why.c_str(),
            static_cast<unsigned long long>(ds[1] > sum ? ds[1] - sum : 0), static_cast<unsigned long long>(dv),
            static_cast<unsigned long long>(dm));
    }
    if (focusCullMode.load() != 1) return;
    static uint64_t last[10] = {};
    const uint64_t now[10] = {fc.dispatches.load(),     fc.dual.load(),      fc.finalizes.load(),
                              fc.barriers.load(),       fc.copies.load(),    fc.skipped.load(),
                              fc.fixedHits.load(),      fc.ringViews.load(), fc.eyesFrustums.load(),
                              fc.reflectedInline.load()};
    uint64_t d[10];
    for (int i = 0; i < 10; ++i) d[i] = now[i] - last[i], last[i] = now[i];
    std::string why;
    {
        std::lock_guard<std::mutex> lock(fc.whyLock);
        why = fc.lastWhy.empty() ? "none" : fc.lastWhy;
    }
    AcquireSRWLockShared(&fc.lock);
    const cull::Compare c = fc.last;
    const size_t setups = fc.setups.size();
    const uint64_t ours = fc.oursBytes;
    ReleaseSRWLockShared(&fc.lock);
    auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    logf(
        "d3d12 multiview: focus cull %s: last second %llu culling dispatches made again (%llu with two frustums), %llu "
        "finalize(s), %llu barriers and %llu copies mirrored, %llu skipped (last why: %s); setups %zu followed (%llu "
        "made, %llu not culled, %llu let go in all; ours %llu MB); pipelines %llu culling, %llu finalize; last "
        "sample: focus instances %llu of the eyes' %llu (%.1f%% culled), %u of %u commands at 0 where the eyes' "
        "aren't; our views %llu in fixed slots, %llu in ring slots; %llu dual cullings with the eyes' frustums (no "
        "focus geometry); %llu reflections read at a dispatch",
        fc.off.load() ? "OFF" : "on", u(d[0]), u(d[1]), u(d[2]), u(d[3]), u(d[4]), u(d[5]), why.c_str(), setups,
        u(fc.setupsMade.load()), u(fc.setupsRefused.load()), u(fc.setupsLetGo.load()), u(ours >> 20),
        u(fc.cullPipes.load()), u(fc.finalizePipes.load()), u(c.ourInstances), u(c.gameInstances),
        c.gameInstances ? 100.0 * (1.0 - double(c.ourInstances) / double(c.gameInstances)) : 0.0, c.culled, c.commands,
        u(d[6]), u(d[7]), u(d[8]), u(d[9]));
}

// The debug source: the room texture that got the most focus passes as a first render target last frame (the scene
// colour, in ACE: its opaque and transparent passes); this frame's tallies.
std::atomic<ID3D12Resource*> debugSource{nullptr};
SRWLOCK tallyLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, uint64_t> tallies;
std::unordered_map<ID3D12Resource*, uint64_t> talliesLast;  // (under tallyLock) last frame's: the scene candidates
std::atomic<uint64_t> debugSkipped[4] = {};  // not the source, multisampled, no geometry, not active / off
enum { kSkipNotSource, kSkipMsaa, kSkipGeometry, kSkipOff };

// A pass ends (its targets rebound, or its list closed): when it drew focus passes into the debug source, slice 1's focus
// views are copied from the state the pass left it in (tracked: bound as a render target, then the game's barriers on
// it). Independent of where or how the game moves the texture next.
bool post_fallback();
void scene_copy(List* l, ListState& s, ID3D12Resource* target);
void role_copies(List* l, ListState& s);  // (focus_aa's depth and vectors copies, below)
void finish_pass(List* l, ListState& s) {
    if (s.passFocusDraws && !prof::phase_no_deferred(s.profPhase)) {  // (the GPU profile's P1-P3: no focus AA)
        const uint64_t timed = prof_begin(l, s);
        role_copies(l, s);
        prof::end(l, timed, prof::kAaInputs);
    }
    if (!s.debugTarget || !s.passFocusDraws) return;
    ID3D12Resource* target = s.debugTarget;
    const uint32_t drawn = s.passFocusDraws;
    s.passFocusDraws = 0;
    AcquireSRWLockExclusive(&tallyLock);
    tallies[target] += drawn;
    ReleaseSRWLockExclusive(&tallyLock);
    if (!prof::phase_no_post(s.profPhase)) {  // (the GPU profile's P2/P3: no final pass made again to read it)
        const uint64_t timed = prof_begin(l, s);
        scene_copy(l, s, target);  // (the post chain off: the scene colour's slice 1 kept for the final pass)
        prof::end(l, timed, prof::kSceneCopy);
    }
    if (!(opts.debugImage || post_fallback()) || !is_active()) {
        debugSkipped[kSkipOff].fetch_add(1);
        return;
    }
    ID3D12Resource* source = debugSource.load();
    if (source && source != target) {
        debugSkipped[kSkipNotSource].fetch_add(1);
        return;
    }
    Room room;
    Geometry g;
    if (!room_of(target, &room) || (room.samples > 1 && is_typeless(readable(room.format)))) {
        debugSkipped[kSkipMsaa].fetch_add(1);  // (a multisampled target is resolved: only a typeless one can't be)
        return;
    }
    if (!geometry_now(g)) {
        debugSkipped[kSkipGeometry].fetch_add(1);
        return;
    }
    debug_copy(l, target, room, s.debugState, s.focusSlot);
    bump(kDebugPassesEnded);
}

// ---- F1b stage 1 (option A): the game's post passes made a second time on slice 1 ----
//
// A full-screen draw outside a stereo pass, or a dispatch, whose outputs are all room textures and whose room reads go
// through small descriptor tables is made again on slice 1 at the same coordinates (cut to the focus views' area):
// its targets through slice-1 views, each table that names a room texture remade in the tail of the game's heap with
// slice-1 views in place of the room ones (copied from the CPU-heap slot each descriptor came from, or made again from
// its record), a veil (the atlas at 1 / 2^k: bloom, blur levels made from the eyes) resampled per focus box into a
// texture of ours first. Never a pass with any other output: a histogram, a tile list, a buffer.

struct PostVeil {
    ID3D12Resource* source = nullptr;
    ComPtr<ID3D12Resource> ours;
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES state =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    uint32_t mips = 1;
    D3D12_RESOURCE_DESC made{};  // the source's desc ours was made for (made again when it changes)
};
// Stage 3: a texture of ours shaped as the game's upscaler output, holding our upscaled focus view at 0,0: what the
// doubled pass that reads that output reads in its place.
struct PostHand {
    ComPtr<ID3D12Resource> ours;
    D3D12_RESOURCE_DESC made{};
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
};
// Why a pass that would be doubled was kept single this frame for a passing reason (the focus image is held then).
enum Transient { kTrRing, kTrVeilState, kTrThreads, kTrVeilMade, kTrHand, kTransients };
constexpr const char* kTransientNames[kTransients] = {"heap tail full", "veil state unknown", "numthreads unknown",
                                                      "veil texture refused", "hand-back texture refused"};
// The slice probe's kit (one probe in flight at a time; its buffers kept while the size is the same).
struct ProbeKit {
    ComPtr<ID3D12Resource> before, after, slice1, result, readback, zero;
    uint64_t bytes = 0;
};
struct Probe {
    ID3D12Resource* output = nullptr;  // (identity only)
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0, words = 0;
    uint64_t frame = 0;
    std::atomic<int> queue{-1};
    std::atomic<uint64_t> value{0};
    ID3D12Fence* fence = nullptr;  // (our own list's: debug.fence, alive for the session) else the queue's
    int source = -1;               // (the check's: the focus image source it was recorded with, FocusFrom)
};
struct Post {
    std::mutex lock;  // veils, hands, uavStore, the probe kit
    std::unordered_map<ID3D12Resource*, std::unique_ptr<PostVeil>> veils;
    std::unordered_map<ID3D12Resource*, std::unique_ptr<PostHand>> hands;
    std::unordered_map<int, bool> uavStore;  // a format's typed UAV stores
    std::mutex setupLock;                    // root, pso, tried, the probe's
    std::atomic<bool> ready{false}, probeReady{false};
    ComPtr<ID3D12RootSignature> root, probeRoot;
    ComPtr<ID3D12PipelineState> pso, probePso;
    bool tried = false, probeTried = false;
    SRWLOCK sayLock = SRWLOCK_INIT;
    std::unordered_set<uint64_t> said;  // (pipeline, verdict) pairs logged
    std::atomic<ID3D12Resource*> lastOutput{nullptr}, finalSource{nullptr};
    // This frame (frame() takes them): doubled passes, passes kept single for a passing reason, doubled passes that
    // read an atlas-size texture outside the room.
    std::atomic<uint32_t> doubled{0}, transient[kTransients] = {}, atlasOther{0};
    std::atomic<bool> held{false};  // the focus image held: last frame's post wasn't whole
    // This frame's last pass kept single that read the room and wrote a display format (a display-format output
    // preferred): the pass that should have made the focus image, named when it is held.
    struct Single {
        ID3D12PipelineState* pso = nullptr;
        ID3D12Resource* output = nullptr;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool dispatch = false;
        const char* why = nullptr;
        bool feedsFinal = false;  // it writes the final pass's input (named first: the pass the focus image lacks)
    };
    SRWLOCK singleLock = SRWLOCK_INIT;
    Single single;
    std::atomic<int> block{0};      // 0 on; 1 not an NVIDIA adapter; 2 the slice probe failed
    std::atomic<bool> anyAdapter{false};
    ProbeKit kit;
    std::shared_ptr<Probe> probe;  // in flight (under lock)
    std::atomic<uint64_t> nextProbe{0};
    std::atomic<uint32_t> probesDone{0}, probesInconclusive{0};
    std::atomic<uint32_t> lastChanged{0}, lastDiffers{0};  // the last probe's counts (the tests)
    // The final pass (the image submitted to OpenXR traced back): our texture (atlas-size, the target's format family,
    // a render target at rest) and its RTV; this frame's final passes and the image they wrote; the focus image's
    // source as shown (FocusFrom, the gate below).
    std::mutex finalLock;
    ComPtr<ID3D12Resource> finalTex;
    ComPtr<ID3D12DescriptorHeap> finalRtvHeap;
    D3D12_RESOURCE_DESC finalMade{};
    DXGI_FORMAT finalView = DXGI_FORMAT_UNKNOWN, finalCopy = DXGI_FORMAT_UNKNOWN;
    std::atomic<uint32_t> finalThis{0};
    std::atomic<ID3D12Resource*> finalImage{nullptr};
    PlainRtv checkEye{};  // (under finalLock) the submitted image the final pass last wrote: the check's eye
    std::atomic<uint64_t> finalPasses{0};
    std::atomic<int> from{0};
    // The submitted swap chain's format (its first image's: the focus image's family) and the image format last said.
    std::atomic<int> chainFormat{DXGI_FORMAT_UNKNOWN}, imageSaid{-1};
    // Slice 1's freshness: this frame's reads of a room texture whose slice 1 was stale and couldn't be filled.
    std::atomic<uint32_t> stale{0};
    // The check (opts.check): one readback in flight (stamped as a probe is), its regions (groups: 0 the focus image's
    // box edge, 1 the eye's, 2 inside the box (focus), 3 the eye's same region, 4 the tonemap input's slice 1 there,
    // 5 its slice 0), and the verdict's run.
    struct CheckRegion {
        uint64_t offset = 0;
        uint32_t w = 0, h = 0, pitch = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        int group = 0;
    };
    std::shared_ptr<Probe> check;     // (under lock)
    ComPtr<ID3D12Resource> checkBuf;  // (under lock)
    uint64_t checkBufBytes = 0;
    CheckRegion regions[24];  // (under lock) groups 6, 7: eye 1's box edge (focus, eye)
    uint32_t nRegions = 0;
    std::atomic<bool> checkDue{true}, checkHold{false};
    uint64_t checkTick = 0;  // (frame() only)
    uint32_t checkBad = 0;
    double lastInMean = -1, lastInMax = -1;
    double lastFocus = -1, lastEye = -1, lastRatio = 0;  // (under lock: check_last)
    uint32_t checksDone = 0;
    int lastCheckSource = -1;  // (under lock) the focus image source the last check read
    // The shown source's hysteresis (frame() only): the frames since a final pass was drawn again, this second's frames
    // with and without one.
    SourceGate gate;
    uint32_t framesSinceFinal = UINT32_MAX / 2;
    uint32_t secondWith = 0, secondWithout = 0;
    // The post chain off: the scene colour room the final pass is fed from (pick_scene's choice, `sceneHow` how), our
    // copy of its slice 1 (atlas-size, single-sample, its format; a shader resource at rest), the room it was copied
    // from and the frame it was copied in (the final pass reads it within 2 frames, else it stays single).
    std::atomic<ID3D12Resource*> sceneRoom{nullptr}, sceneCopied{nullptr};
    std::atomic<int> sceneHow{0};
    std::atomic<uint64_t> sceneFrame{0}, sceneCopies{0};
    std::mutex sceneLock;
    ComPtr<ID3D12Resource> sceneTex;  // (under sceneLock)
    D3D12_RESOURCE_DESC sceneMade{};  // (under sceneLock)
    // The chain off with a display-referred final input (display_tail): the rooms of its display tail as the last final
    // pass found them, the frame it did, and the frame each one's slice 1 was last drawn by its pass made again; the
    // final pass's last input (B3: the pass kept single that writes it is the one named when held).
    std::mutex tailLock;
    std::vector<const void*> tailRooms;                   // (under tailLock)
    uint64_t tailFrame = 0;                               // (under tailLock)
    std::unordered_map<const void*, uint64_t> tailDrawn;  // (under tailLock)
    std::atomic<const void*> finalInput{nullptr};
    // D5: the game's AA or post path as the final pass sees it (the scene colour's samples, the final pass's pipeline).
    std::atomic<const void*> pathPso{nullptr};
    std::atomic<int> pathSamples{-1};
};
Post post;
constexpr uint64_t kCheckFrames =
    120;  // a check's readback not back after these frames: dropped, the next one recorded
constexpr D3D12_RESOURCE_STATES kSceneRest =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
std::atomic<uint32_t> sourceHoldMs{2000};
bool post_fallback() {
    return post.from.load(std::memory_order_relaxed) == static_cast<int>(FocusFrom::kDebugFallback);
}
constexpr uint64_t kProbeEvery = 900;  // frames between slice probes (one at the first doubled dispatch)

// A resource of the game's released (its sentinel) or a room texture dropped: ours made for it retired.
void forget_post(ID3D12Resource* r) {
    std::vector<ComPtr<ID3D12Resource>> gone;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        if (const auto it = post.veils.find(r); it != post.veils.end()) {
            gone.push_back(std::move(it->second->ours));
            post.veils.erase(it);
            bump(kVeilsRetired);
        }
        if (const auto it = post.hands.find(r); it != post.hands.end()) {
            gone.push_back(std::move(it->second->ours));
            post.hands.erase(it);
        }
    }
    for (auto& g : gone) bury(std::move(g));  // (lists recorded before may still read them)
}

bool post_blocked() {
    return post.block.load(std::memory_order_relaxed) != 0;
}

// ---- the post chain off: the final pass fed from the stereo-drawn scene colour's slice 1 ----

// A stereo pass into the scene colour room ended (finish_pass): its slice 1's focus views copied into ours (a
// multisampled one resolved whole), from the state the pass left it in, on its own list; the last one before the final
// pass is what it reads. Never with the chain on or in the debug mode.
void scene_copy(List* l, ListState& s, ID3D12Resource* target) {
    if (!(opts.stages & kStagePost) || opts.postChain || opts.debugImage || !is_active() || !device ||
        target != post.sceneRoom.load(std::memory_order_relaxed))
        return;
    Room room;
    Geometry g;
    if (!room_of(target, &room) || !geometry_now(g)) return;
    const bool ms = room.samples > 1;
    const DXGI_FORMAT typed = readable(room.format);
    if (ms && (is_typeless(typed) || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)) {
        if (say(kSayScene, 16))
            logf("d3d12 multiview: post: scene copy of room %p (fmt %d, %u samples) not made: %s",
                 static_cast<void*>(target), static_cast<int>(room.format), room.samples,
                 ms && is_typeless(typed) ? "a multisampled typeless format with no typed member to resolve by"
                                          : "a resolve on a list that isn't a direct one");
        return;
    }
    const D3D12_RESOURCE_DESC rd = real_desc(target);
    ComPtr<ID3D12Resource> ours;
    {
        std::lock_guard<std::mutex> lock(post.sceneLock);
        const D3D12_RESOURCE_DESC& m = post.sceneMade;
        if (!post.sceneTex || m.Width != rd.Width || m.Height != rd.Height || m.Format != room.format) {
            const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                        0,
                                        rd.Width,
                                        rd.Height,
                                        1,
                                        1,
                                        room.format,
                                        {1, 0},
                                        D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        D3D12_RESOURCE_FLAG_NONE};
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            ComPtr<ID3D12Resource> made;
            Own own;
            if (!vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramFinal) ||
                FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSceneRest, nullptr,
                                                       IID_PPV_ARGS(&made)))) {
                if (say(kSayScene, 16))
                    logf(
                        "d3d12 multiview: post: scene copy texture %llux%u fmt %d not made (the memory guard, or "
                        "refused): the final pass stays single",
                        static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format));
                return;
            }
            bury(std::move(post.sceneTex));  // (lists recorded before may still read it)
            post.sceneTex = made;
            post.sceneMade = d;
            logf(
                "d3d12 multiview: post: scene copy: our texture %llux%u fmt %d made for room %p (%u sample(s)): the "
                "final pass's colour inputs read from it",
                static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
                static_cast<void*>(target), room.samples);
        }
        ours = post.sceneTex;
    }
    const UINT second = subresource(0, 1, 0, room.mips, 2);
    const D3D12_RESOURCE_STATES srcOp = ms ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE,
                                dstOp = ms ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_RESOURCE_BARRIER to[2] = {}, back[2] = {};
    UINT nb = 0;
    if (s.debugState != srcOp) to[nb++].Transition = {target, second, s.debugState, srcOp};
    to[nb++].Transition = {ours.Get(), 0, kSceneRest, dstOp};
    for (UINT i = 0; i < nb; ++i) {
        back[i] = to[i];
        std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = second;
    const D3D12_BOX box{
        0, 0, 0, static_cast<UINT>(std::min<uint64_t>(2ull * g.focusW, rd.Width)), std::min<UINT>(g.focusH, rd.Height),
        1};
    if (!safe_barriers(kSiteDebugCopy, to, nb) ||
        (ms ? !safe_resolve(kSiteDebugCopy, ours.Get(), 0, target, second, typed)
            : !safe_copy(kSiteDebugCopy, dst, 0, 0, 0, src, &box)))
        return;
    {
        Own own;
        barrierOriginal(l, nb, to);
        if (ms)
            resolveOriginal(l, ours.Get(), 0, target, second, typed);
        else
            copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
        barrierOriginal(l, nb, back);
    }
    post.sceneCopied.store(target, std::memory_order_relaxed);
    post.sceneFrame.store(frames.load(), std::memory_order_relaxed);
    if (post.sceneCopies.fetch_add(1) < 2)
        logf(
            "d3d12 multiview: post: scene copy: room %p's slice 1 (fmt %d, %u sample(s)) %s into ours as its stereo "
            "pass ended",
            static_cast<void*>(target), static_cast<int>(room.format), room.samples,
            ms ? "resolved whole" : "copied (the focus views)");
}

// focus_aa's deferred list reads its inputs from textures of ours, never from the game's rooms: the scene colour
// copy above (sceneTex), and the depth and vectors rooms' slice 1 copied the same way at the end of the stereo pass
// that drew them (on the game's list, from the state that pass left them in). Which rooms: the ones the last queued
// work took (aaRoleRoom). The vectors' copy notes the pipeline that drew them (its velocity encoding).
std::atomic<ID3D12Resource*> aaRoleRoom[3] = {};  // the rooms the last queued work took as colour, depth, vectors
struct RoleCopy {
    ComPtr<ID3D12Resource> tex;
    D3D12_RESOURCE_DESC made{};
    ID3D12Resource* room = nullptr;
    uint64_t frame = 0;            // frames when copied
    const void* writer = nullptr;  // the pipeline that last drew into it (the vectors': its velocity encoding)
};
std::mutex roleLock;
RoleCopy roleCopy[3];  // [1] depth, [2] vectors (under roleLock)
bool state_in_list(const ListState& s, ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out);  // (below)
// Detailed logs (SIM_QVFR_LOG_LEVEL=debug) only, once: whether the depth texture the game hands its upscaler holds the
// scene depth's values (a copy, the same Z convention): the left eye's centre texel of each (slice 0, mip 0), read
// back and logged ("focus aa: depth check: ...").
DXGI_FORMAT aa_typed(DXGI_FORMAT f);                                  // (below)
thread_local ID3D12GraphicsCommandList* deferredRecording = nullptr;  // our deferred list while it's recorded
struct DepthCheck {
    std::mutex lock;
    ComPtr<ID3D12Resource> eye, readback;
    int stage = 0;  // 0 not started, 1 the scene depth's slice 0 copied, 2 both texels copied, 3 logged
    uint64_t frame = 0;
    ID3D12Resource* gameDepth = nullptr;
} depthCheck;
void depth_check_copy(List* l, ID3D12Resource* room, D3D12_RESOURCE_STATES st, const Room& info) {
    std::lock_guard<std::mutex> lock(depthCheck.lock);
    if (depthCheck.stage != 0 || !device) return;
    const D3D12_RESOURCE_DESC rd = real_desc(room);
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                rd.Width,
                                rd.Height,
                                1,
                                1,
                                DXGI_FORMAT_R32_FLOAT,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT}, rp{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1024, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    Own own;
    if (info.format != DXGI_FORMAT_R32_TYPELESS && info.format != DXGI_FORMAT_D32_FLOAT) return;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&depthCheck.eye))) ||
        FAILED(device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&depthCheck.readback))))
        return;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {room, subresource(0, 0, 0, info.mips, 2), st, D3D12_RESOURCE_STATE_COPY_SOURCE};
    D3D12_TEXTURE_COPY_LOCATION to{depthCheck.eye.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        from{room, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    from.SubresourceIndex = b.Transition.Subresource;
    if (st != D3D12_RESOURCE_STATE_COPY_SOURCE) barrierOriginal(l, 1, &b);
    copyRegionOriginal(l, &to, 0, 0, 0, &from, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    if (st != D3D12_RESOURCE_STATE_COPY_SOURCE) barrierOriginal(l, 1, &b);
    depthCheck.stage = 1;
}
void depth_check_compare(ID3D12Resource* gameDepth);  // (in our deferred list, below)
void depth_check_log() {                              // (once a second: the readback, a few frames after its copies)
    std::lock_guard<std::mutex> lock(depthCheck.lock);
    if (depthCheck.stage != 2 || frames.load() < depthCheck.frame + 4) return;
    float v[2] = {};
    uint8_t* q = nullptr;
    if (SUCCEEDED(depthCheck.readback->Map(0, nullptr, reinterpret_cast<void**>(&q)))) {
        std::memcpy(&v[0], q, 4);
        std::memcpy(&v[1], q + 512, 4);
        depthCheck.readback->Unmap(0, nullptr);
    }
    logf(
        "d3d12 multiview: focus aa: depth check: the left eye's centre: the scene depth %.6f, the depth the game hands "
        "its upscaler (room %p) %.6f: %s",
        v[0], static_cast<void*>(depthCheck.gameDepth), v[1],
        std::fabs(v[0] - v[1]) < 1e-6f ? "the same (a copy, the same Z)" : "DIFFERENT (not a plain copy)");
    depthCheck.stage = 3;
    depthCheck.eye.Reset();
}
void role_copy(List* l, ListState& s, ID3D12Resource* room, int role) {
    Room info;
    Geometry g;
    if (!room_of(room, &info) || !geometry_now(g) || !device) return;
    const D3D12_RESOURCE_DESC rd = real_desc(room);
    const bool depth = (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const auto refuse = [&](const char* why) {
        if (say(kSayFocusAaRole, 8))
            logf("d3d12 multiview: focus aa: the %s room %p (fmt %d) not copied at its pass's end: %s",
                 role == 1 ? "depth" : "vectors", static_cast<void*>(room), static_cast<int>(info.format), why);
    };
    if (info.samples != 1) return refuse("multisampled");
    if (depth && (info.format == DXGI_FORMAT_R24G8_TYPELESS || info.format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                  info.format == DXGI_FORMAT_D24_UNORM_S8_UINT || info.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT))
        return refuse("a depth format with stencil (its planes aren't copied)");
    // Its state now: this list's barriers; else as bound (a render target, a writable depth view: the states D3D12
    // asks for while bound).
    D3D12_RESOURCE_STATES st{};
    if (!state_in_list(s, room, 0, st)) {
        if (room == s.dsRoomResource)
            st = s.dsReadOnly ? D3D12_RESOURCE_STATE_DEPTH_READ : D3D12_RESOURCE_STATE_DEPTH_WRITE;
        else
            st = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (room == s.dsRoomResource && s.dsReadOnly) return refuse("a read-only depth view (its state isn't one)");
    }
    ComPtr<ID3D12Resource> ours;
    {
        std::lock_guard<std::mutex> lock(roleLock);
        RoleCopy& c = roleCopy[role];
        // (a depth texture's copy in the colour format of its family: R32F for D32 / R32_TYPELESS)
        const DXGI_FORMAT fmt = !depth ? info.format
                                : info.format == DXGI_FORMAT_D16_UNORM || info.format == DXGI_FORMAT_R16_TYPELESS
                                    ? DXGI_FORMAT_R16_UNORM
                                    : DXGI_FORMAT_R32_FLOAT;
        if (!c.tex || c.made.Width != rd.Width || c.made.Height != rd.Height || c.made.Format != fmt) {
            const D3D12_RESOURCE_DESC d{
                D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                0,
                rd.Width,
                rd.Height,
                1,
                1,
                fmt,
                {1, 0},
                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                // (the vectors: camera motion written into them, camera_motion)
                role == 2 ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            ComPtr<ID3D12Resource> made;
            Own own;
            if (!vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramFinal) ||
                FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSceneRest, nullptr,
                                                       IID_PPV_ARGS(&made))))
                return refuse("our texture not made (the memory guard, or refused)");
            bury(std::move(c.tex));
            c.tex = made;
            c.made = d;
            logf(
                "d3d12 multiview: focus aa: our %s copy %llux%u fmt %d made for room %p (focus_aa's input in its "
                "deferred list)",
                role == 1 ? "depth" : "vectors", static_cast<unsigned long long>(d.Width), d.Height,
                static_cast<int>(d.Format), static_cast<void*>(room));
        }
        ours = c.tex;
    }
    const UINT second = subresource(0, 1, 0, info.mips, 2);
    D3D12_RESOURCE_BARRIER to[2] = {}, back[2] = {};
    UINT nb = 0;
    if (st != D3D12_RESOURCE_STATE_COPY_SOURCE)
        to[nb++].Transition = {room, second, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
    to[nb++].Transition = {ours.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_COPY_DEST};
    for (UINT i = 0; i < nb; ++i) {
        back[i] = to[i];
        std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{room, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = second;
    // (a depth-stencil texture copies only whole; the vectors only their focus views)
    const D3D12_BOX box{
        0, 0, 0, static_cast<UINT>(std::min<uint64_t>(2ull * g.focusW, rd.Width)), std::min<UINT>(g.focusH, rd.Height),
        1};
    if (!safe_barriers(kSiteDebugCopy, to, nb) || !safe_copy(kSiteDebugCopy, dst, 0, 0, 0, src, depth ? nullptr : &box))
        return refuse("refused by the copy's validation");
    {
        Own own;
        barrierOriginal(l, nb, to);
        copyRegionOriginal(l, &dst, 0, 0, 0, &src, depth ? nullptr : &box);
        barrierOriginal(l, nb, back);
    }
    if (role == 1 && log_debug()) depth_check_copy(l, room, st, info);
    std::lock_guard<std::mutex> lock(roleLock);
    RoleCopy& c = roleCopy[role];
    c.room = room;
    c.frame = frames.load(std::memory_order_relaxed);
    c.writer = s.gamePso;
}
// The depth: the scene's own depth target (the writable depth room a stereo pass into the scene colour binds), at the
// end of each such pass (the last one in the frame is the depth the scene ends with). Never the depth room the game
// hands its upscaler: that one is made from it by a pass (a copy or a hi-Z build) which, with the post chain off, is
// kept single, so its slice 1 holds no focus views at all. The vectors: their room, at the end of the stereo pass that
// drew it.
void role_copies(List* l, ListState& s) {
    if (!aa_auto() || !(opts.stages & kStagePost) || opts.postChain || !is_active()) return;
    ID3D12Resource* const vectorsRoom = aaRoleRoom[2].load(std::memory_order_relaxed);
    ID3D12Resource* const scene = post.sceneRoom.load(std::memory_order_relaxed);
    bool sceneBound = !scene;
    for (uint32_t i = 0; i < s.targetRoomsN; ++i) {
        ID3D12Resource* r = s.targetRooms[i];
        sceneBound = sceneBound || r == scene;
        if (r && r == vectorsRoom && r != s.dsRoomResource) role_copy(l, s, r, 2);
    }
    if (s.dsRoomResource && !s.dsReadOnly && sceneBound) role_copy(l, s, s.dsRoomResource, 1);
}

// At the final pass (the chain off): its input chosen among every 2D texture it reads, rooms or not (the most
// colour-like view format: with rooms for render targets and depth only, its colour input is a texture a compute pass
// wrote), the scene colour room chosen (pick_scene: the stereo passes' colour target that input descends from by the
// pass graph, else the most colour-like most drawn one; logged at each change), and our copy of its slice 1 when it
// was copied in the last 2 frames. Null, or why it stays single.
std::atomic<bool> finalRoomsOnly{false};  // (the tests' control: the input chosen among room reads only, as before)
std::atomic<bool> tailOff{false};         // (the tests' control: no display tail, as before)
// MSAA (msaa_focus_off): the focus views off on purpose while the scene colour is multisampled and the final pass's
// input comes through a pass we don't make again (the game's resolve); its compute shader's hash when seen.
std::atomic<bool> msaaFocusOff{false};
std::atomic<unsigned long long> msaaResolveCs{0};
void msaa_decide(ID3D12Resource* scene, ID3D12Resource* input, int how, const std::vector<const void*>& path) {
    Room room{};
    const uint32_t samples = scene && room_of(scene, &room) ? room.samples : 0;
    const bool allRooms = std::all_of(path.begin(), path.end(), [](const void* x) {
        return room_of(static_cast<ID3D12Resource*>(const_cast<void*>(x)));
    });
    const bool off = msaa_focus_off(samples, room_of(input), how == 1, allRooms);
    if (msaaFocusOff.exchange(off) == off) return;
    if (off)
        logf(
            "d3d12 multiview: post: focus views off: the game's MSAA resolve (cs %016llx) isn't made again for the "
            "focus views (no focus path for MSAA yet); scene colour %p at %u samples, the final pass's input %p (%s, "
            "%s); on again when the scene colour is single-sampled",
            msaaResolveCs.load(), static_cast<void*>(scene), samples, static_cast<void*>(input),
            room_of(input) ? "a room" : "not a room",
            how != 1   ? "no lineage to the scene colour"
            : allRooms ? "its lineage all rooms"
                       : "through a non-room pass");
    else
        logf("d3d12 multiview: post: focus views on again: the scene colour %p is single-sampled (%u sample(s))",
             static_cast<void*>(scene), samples);
}
const char* final_scene(ID3D12Resource* const* reads, const DXGI_FORMAT* formats, uint32_t n, ID3D12Resource*& tex,
                        ID3D12Resource*& scene, ID3D12Resource*& input, const char* who = "final pass") {
    tex = scene = input = nullptr;
    int inputRank = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (colour_rank(formats[i]) > inputRank) inputRank = colour_rank(formats[i]), input = reads[i];
    if (!input) return "it reads no colour 2D texture (nothing to feed from the scene colour)";
    std::vector<SceneCandidate> cands;
    AcquireSRWLockShared(&tallyLock);
    for (const auto* m : {&tallies, &talliesLast})
        for (const auto& [r, k] : *m) {
            Room room{};
            if (!room_of(r, &room)) continue;
            const auto it =
                std::find_if(cands.begin(), cands.end(), [&](const SceneCandidate& c) { return c.room == r; });
            if (it != cands.end())
                it->draws += k;
            else
                cands.push_back({r, room.format, k});
        }
    ReleaseSRWLockShared(&tallyLock);
    std::vector<const void*> path;
    const auto isCandidate = [&](const void* x) {
        return std::any_of(cands.begin(), cands.end(),
                           [&](const SceneCandidate& c) { return c.room == x && colour_rank(c.format) > 0; });
    };
    AcquireSRWLockShared(&graphLock);
    const void* anc = graph.ancestor(input, isCandidate, &path);
    ReleaseSRWLockShared(&graphLock);
    int how = 0;
    auto* pick = static_cast<ID3D12Resource*>(const_cast<void*>(pick_scene(cands, anc, how)));
    ID3D12Resource* was = post.sceneRoom.load(std::memory_order_relaxed);
    // (a frame whose graph lacks the path keeps the room the path named while it is still drawn: no flip)
    if (how == 2 && was && post.sceneHow.load() == 1 && isCandidate(was)) pick = was, how = 1;
    // (none this frame: the last one kept, so its copy is taken again as soon as its stereo passes return)
    if ((pick && (pick != was || how != post.sceneHow.load())) || (!pick && post.sceneHow.exchange(0) != 0)) {
        if (pick) post.sceneRoom.store(pick, std::memory_order_relaxed), post.sceneHow.store(how);
        if (say(kSaySceneRoom, 32)) {
            std::string route;
            for (size_t i = 0; i < path.size(); ++i) {
                Room nr{};
                char t[64];
                if (room_of(static_cast<ID3D12Resource*>(const_cast<void*>(path[i])), &nr))
                    std::snprintf(t, sizeof(t), "%sroom %p (fmt %d)", i ? " <- " : "", path[i],
                                  static_cast<int>(nr.format));
                else
                    std::snprintf(t, sizeof(t), "%s%p (not a room texture)", i ? " <- " : "", path[i]);
                route += t;
            }
            Room room{};
            const bool known = pick && room_of(pick, &room);
            logf(
                "d3d12 multiview: post: %s input %p (%s, fmt %d) chosen of %u 2D read(s); scene colour: %s %p "
                "(fmt %d, %u sample(s)) of %zu stereo-drawn colour target(s): %s",
                who, static_cast<void*>(input), room_of(input) ? "a room" : "not a room",
                static_cast<int>(real_desc(input).Format), n, pick ? "room" : "none", static_cast<void*>(pick),
                known ? static_cast<int>(room.format) : -1, known ? room.samples : 0, cands.size(),
                how == 1   ? ("the final pass's input descends from it (pass graph: " +
                              (route.empty() ? std::string("kept from an earlier frame") : route) + ")")
                                 .c_str()
                : how == 2 ? "fallback: no stereo-drawn colour target in the final pass's input lineage this frame "
                             "or last: the most colour-like format class, then the most focus draws"
                           : "no stereo pass drew a colour target this frame or last (the final pass stays single; "
                             "the last scene colour kept for when they return)");
        }
    }
    if (pick) msaa_decide(pick, input, how, path);
    if (!pick) return "no colour render target drawn by the stereo passes this frame or last (no scene colour)";
    std::lock_guard<std::mutex> lock(post.sceneLock);
    if (!post.sceneTex || post.sceneCopied.load(std::memory_order_relaxed) != pick ||
        frames.load() > post.sceneFrame.load(std::memory_order_relaxed) + 2)
        return "the scene colour's slice 1 not copied in the last 2 frames (no stereo pass into it ended since)";
    tex = post.sceneTex.Get();
    scene = pick;
    return nullptr;
}

std::string describe_read(ID3D12Resource* r, uint32_t where);  // (below)
// ---- the display tail's textures of ours: an atlas-size LDR texture after the tonemap that isn't a room ----
//
// One texture of ours per such game texture: the atlas's size, one slice, the game's format and its render target /
// UAV flags, its focus views at their places (as slice 1 of a room holds them). The tail pass that writes the game's
// texture is made again into ours (a draw: our RTV over the focus area; a dispatch: our UAV over the focus groups);
// the passes after it read ours (a 2D view of its top mip) where they read the game's. At rest in kTailOursRest; our
// own barriers around each use. Made again with its own RTV heap when the game's texture, the atlas or the view
// format changes; let go when it leaves the tail (the pair buried).
struct TailOurs {
    ComPtr<ID3D12Resource> tex;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;  // (written once when made: a list recording elsewhere may bind it)
    D3D12_RESOURCE_DESC made{};
    DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;  // the RTV's format
    uint64_t bytes = 0;
};
std::mutex tailOursLock;
std::unordered_map<const void*, TailOurs> tailOurs;                            // by the game's texture (tailOursLock)
std::vector<std::pair<uint64_t, ComPtr<ID3D12DescriptorHeap>>> tailHeapGrave;  // (tailOursLock)
constexpr D3D12_RESOURCE_STATES kTailOursRest =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
void tail_ours_bury(TailOurs& m) {  // (tailOursLock)
    if (m.bytes) vram_unmade(kVramDisplayTail, m.bytes);
    m.bytes = 0;
    bury(std::move(m.tex));
    if (m.rtvHeap) tailHeapGrave.emplace_back(frames.load() + kGraveFrames, std::move(m.rtvHeap));
}
// Whether ours can stand in for `d` (an atlas-size 2D texture of one slice and one sample, no depth).
bool tail_ours_can(const D3D12_RESOURCE_DESC& d) {
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1 &&
           !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && !planar_format(d.Format);
}
// Ours for the game's texture `game` (its RTV in `rtvFormat` when one is asked: DXGI_FORMAT_UNKNOWN for none), made or
// made again as needed. Null with why.
ID3D12Resource* tail_ours_for(const Geometry& g, ID3D12Resource* game, DXGI_FORMAT rtvFormat,
                              D3D12_CPU_DESCRIPTOR_HANDLE* rtv, const char*& why) {
    if (!device) return why = "no device yet", nullptr;
    const D3D12_RESOURCE_DESC gd = real_desc(game);
    if (gd.Width != 2ull * g.eyeW || gd.Height != g.eyeH || !tail_ours_can(gd))
        return why = "the display tail's texture isn't one ours can stand in for", nullptr;
    const D3D12_RESOURCE_DESC d{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        0,
        gd.Width,
        gd.Height,
        1,
        1,
        gd.Format,
        {1, 0},
        D3D12_TEXTURE_LAYOUT_UNKNOWN,
        gd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)};
    std::lock_guard<std::mutex> lock(tailOursLock);
    TailOurs& m = tailOurs[game];
    const bool viewChanged = rtvFormat != DXGI_FORMAT_UNKNOWN && m.view != rtvFormat;
    if (!m.tex || m.made.Width != d.Width || m.made.Height != d.Height || m.made.Format != d.Format ||
        m.made.Flags != d.Flags || viewChanged) {
        Own own;
        ComPtr<ID3D12DescriptorHeap> rh;
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
        if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
            FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rh))))
            return why = "our RTV heap for the display tail's texture not made", nullptr;
        const uint64_t bytes = alloc_bytes(device.Get(), d);
        if (!vram_room_for(device.Get(), bytes, kVramDisplayTail))
            return why = "our texture for the display tail left out (the video memory guard)", nullptr;
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        ComPtr<ID3D12Resource> made;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kTailOursRest, nullptr,
                                                   IID_PPV_ARGS(&made)))) {
            vram_unmade(kVramDisplayTail, bytes);
            return why = "our texture for the display tail not made (CreateCommittedResource failed)", nullptr;
        }
        const DXGI_FORMAT view = rtvFormat != DXGI_FORMAT_UNKNOWN ? rtvFormat : m.view;
        if (rh && view != DXGI_FORMAT_UNKNOWN) {
            D3D12_RENDER_TARGET_VIEW_DESC v{};
            v.Format = view;
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            rtvOriginal(device.Get(), made.Get(), &v, rh->GetCPUDescriptorHandleForHeapStart());
        }
        tail_ours_bury(m);
        m.tex = made;
        m.rtvHeap = rh;
        m.made = d;
        m.view = view;
        m.bytes = bytes;
        if (say(kSayTail, 96))
            logf(
                "d3d12 multiview: post: chain off: display tail texture %p %llux%u fmt %d flags 0x%x isn't a room: our "
                "texture %p made for its focus views (at their places in the atlas)",
                static_cast<void*>(game), static_cast<unsigned long long>(gd.Width), gd.Height,
                static_cast<int>(gd.Format), static_cast<unsigned>(gd.Flags), static_cast<void*>(made.Get()));
    }
    if (rtv) {
        if (!m.rtvHeap || m.view == DXGI_FORMAT_UNKNOWN) return why = "our texture has no render target view", nullptr;
        *rtv = m.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    }
    return m.tex.Get();
}
// Ours for the game's texture `game` when one was made (a reader's swap), else null.
ID3D12Resource* tail_ours_of(const void* game) {
    std::lock_guard<std::mutex> lock(tailOursLock);
    const auto it = tailOurs.find(game);
    return it != tailOurs.end() ? it->second.tex.Get() : nullptr;
}
// Whether `r` is one of ours (its state is kTailOursRest outside our own passes).
bool tail_ours_is(const void* r) {
    std::lock_guard<std::mutex> lock(tailOursLock);
    for (const auto& [game, m] : tailOurs)
        if (m.tex.Get() == r) return true;
    return false;
}
// The game's textures still in the tail keep theirs; the others are let go; graves past their frames released.
void tail_ours_keep(const std::vector<const void*>& keep) {
    std::lock_guard<std::mutex> lock(tailOursLock);
    for (auto it = tailOurs.begin(); it != tailOurs.end();)
        if (std::find(keep.begin(), keep.end(), it->first) == keep.end()) {
            tail_ours_bury(it->second);
            it = tailOurs.erase(it);
        } else {
            ++it;
        }
    const uint64_t f = frames.load();
    tailHeapGrave.erase(
        std::remove_if(tailHeapGrave.begin(), tailHeapGrave.end(), [&](const auto& e) { return e.first <= f; }),
        tailHeapGrave.end());
}
std::atomic<bool> tailOursOff{false};  // (the tests' control: no texture of ours, as before)
// A display-referred texture's place in the display tail (display_tail's TailNode).
TailNode tail_node_of(const void* x, const Geometry& g) {
    auto* res = static_cast<ID3D12Resource*>(const_cast<void*>(x));
    if (room_of(res)) return TailNode::kRoom;
    if (!is_live(res)) return TailNode::kNo;
    const D3D12_RESOURCE_DESC d = real_desc(res);
    if (d.Width == 2ull * g.eyeW && d.Height == g.eyeH)
        return tail_ours_can(d) && !tailOursOff.load(std::memory_order_relaxed) ? TailNode::kOurs : TailNode::kNo;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && veil_level(d.Width, d.Height, 2 * g.eyeW, g.eyeH))
        return TailNode::kScaled;
    return TailNode::kSide;
}

// The chain off, at the final pass: whether its input is display-referred (an LDR pass after the tonemap reads the
// tonemap's output: the scene copy can't feed it). If so, its display tail (display_tail) kept for the passes of the
// next frame, which make it again on slice 1 (the first fed from the scene copy); `live`: every tail room's slice 1
// drawn this frame or last, so the final pass reads the rooms' own slice 1. Null (go on), or why it stays single.
const char* final_tail(ID3D12Resource* const* reads, const DXGI_FORMAT* formats, uint32_t n, bool& liveOut) {
    liveOut = false;
    ID3D12Resource* input = nullptr;
    int rank = 0;
    DXGI_FORMAT inputFormat = DXGI_FORMAT_UNKNOWN;
    for (uint32_t i = 0; i < n; ++i)
        if (colour_rank(formats[i]) > rank) rank = colour_rank(formats[i]), input = reads[i], inputFormat = formats[i];
    post.finalInput.store(input, std::memory_order_relaxed);
    Room sceneRoom{};
    ID3D12Resource* scene = post.sceneRoom.load(std::memory_order_relaxed);
    const DXGI_FORMAT sceneFormat =
        scene && room_of(scene, &sceneRoom) ? sceneRoom.format : DXGI_FORMAT_R11G11B10_FLOAT;  // (none yet: HDR)
    std::vector<const void*> found;
    DisplayTail t;
    const bool mismatch = input && scene_feed_mismatch(inputFormat, sceneFormat);
    Geometry g;
    if (mismatch && geometry_now(g)) {
        AcquireSRWLockShared(&graphLock);
        t = display_tail(
            graph, input, [&](const void* x) { return tail_node_of(x, g); },
            [](const void* x) {
                Room r{};
                auto* res = static_cast<ID3D12Resource*>(const_cast<void*>(x));
                return room_of(res, &r) ? r.format : is_live(res) ? real_desc(res).Format : DXGI_FORMAT_UNKNOWN;
            });
        ReleaseSRWLockShared(&graphLock);
        if (!t.why) found = t.rooms;
    } else if (mismatch) {
        t.why = "its input is display-referred while the scene copy is HDR, and no geometry yet";
    }
    tail_ours_keep(found);
    const uint64_t now = frames.load(std::memory_order_relaxed);
    bool changed = false, fresh = !found.empty();
    {
        std::lock_guard<std::mutex> lock(post.tailLock);
        changed = found != post.tailRooms;
        post.tailRooms = found;
        post.tailFrame = now;
        for (const void* r : found) {
            const auto it = post.tailDrawn.find(r);
            fresh = fresh && it != post.tailDrawn.end() && it->second + 1 >= now;
        }
        if (changed)
            for (auto it = post.tailDrawn.begin(); it != post.tailDrawn.end();)
                it = std::find(found.begin(), found.end(), it->first) == found.end() ? post.tailDrawn.erase(it) : ++it;
    }
    // (each change of what the final pass reads, the first one too: a run without a tail says so once)
    static std::atomic<int> saidMismatch{-1};
    if (!changed && found.empty() && saidMismatch.exchange(mismatch ? 1 : 0) != (mismatch ? 1 : 0)) changed = true;
    // (a texture's description for these lines: pointer, size, format, flags, debug name, how it was made)
    const auto named = [&](const void* x) {
        auto* res = static_cast<ID3D12Resource*>(const_cast<void*>(x));
        if (!is_live(res)) return std::string("a texture no longer alive");
        std::string d = describe_read(res, UINT32_MAX);
        const D3D12_RESOURCE_DESC rd = real_desc(res);
        d += std::string(" (") + (room_of(res) ? "a room" : room_verdict_name(room_verdict(rd, 2 * g.eyeW, g.eyeH))) +
             ")";
        return d;
    };
    if (changed && say(kSayTail, 96)) {
        if (found.empty()) {
            logf("d3d12 multiview: post: chain off: no display tail now (the final pass reads %s): %s%s%s",
                 mismatch ? "a display-referred input" : "an HDR input, fed from the scene copy",
                 mismatch ? t.why : "as before", t.blocker ? "; it stops at " : "",
                 t.blocker ? (named(t.blocker) + ": " + tail_node_name(tail_node_of(t.blocker, g))).c_str() : "");
        } else {
            std::string route;
            for (size_t i = 0; i < found.size(); ++i) {
                char one[96];
                std::snprintf(
                    one, sizeof(one), "%s%s %p (fmt %d)", route.empty() ? "" : " <- ",
                    t.kinds[i] == TailNode::kRoom ? "room" : "ours for", found[i],
                    static_cast<int>(real_desc(static_cast<ID3D12Resource*>(const_cast<void*>(found[i]))).Format));
                route += one;
            }
            for (const void* sd : t.sides)
                logf("d3d12 multiview: post: chain off: display tail: side input %s read as it is, not followed",
                     named(sd).c_str());
            logf(
                "d3d12 multiview: post: chain off: the final pass's input %p is display-referred (fmt %d) while the "
                "scene copy is HDR (fmt %d): its display tail %s, first fed from %zu HDR read(s) (%p): its passes made "
                "again on slice 1 from the next frame (the first fed from the scene copy), the final pass reads their "
                "slice 1",
                static_cast<void*>(input), static_cast<int>(inputFormat), static_cast<int>(sceneFormat), route.c_str(),
                t.heads.size(), t.heads.empty() ? nullptr : t.heads[0]);
        }
    }
    if (!mismatch) return nullptr;
    if (t.why) return t.why;
    if (!fresh)
        return "its input is display-referred while the scene copy is HDR, and its display tail's slice 1 isn't drawn "
               "this frame or last (the tail's passes made again from the next frame)";
    liveOut = true;
    return nullptr;
}
// D5: one line each time the game's AA or post path changes as the final pass sees it: the scene colour's samples
// (MSAA on or off) or the final pass's pipeline (a pass added after the tonemap, an AA mode's own resolve).
void note_path(ID3D12PipelineState* pso) {
    Room room{};
    ID3D12Resource* scene = post.sceneRoom.load(std::memory_order_relaxed);
    const int samples = scene && room_of(scene, &room) ? static_cast<int>(room.samples) : 0;
    const void* was = post.pathPso.exchange(pso);
    const int wasSamples = post.pathSamples.exchange(samples);
    if ((was == pso && wasSamples == samples) || !say(kSayPath, 32)) return;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(pso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    logf(
        "d3d12 multiview: post: the game's AA or post path changed: the scene colour %p at %d sample(s) (was %d), the "
        "final pass pipeline %p %016llx %016llx (was %p)",
        static_cast<void*>(scene), samples, wasSamples, static_cast<void*>(pso),
        static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second), was);
}
// Whether a draw into `targets` is a pass of the display tail (made again on slice 1 with the chain off).
bool tail_pass(ID3D12Resource* const* targets, uint32_t n) {
    std::lock_guard<std::mutex> lock(post.tailLock);
    if (post.tailRooms.empty() || post.tailFrame + 2 < frames.load(std::memory_order_relaxed)) return false;
    for (uint32_t i = 0; i < n; ++i)
        if (std::find(post.tailRooms.begin(), post.tailRooms.end(), targets[i]) != post.tailRooms.end()) return true;
    return false;
}
// Whether the display tail holds anything now (a dispatch is then looked at for a write of one).
bool tail_any() {
    std::lock_guard<std::mutex> lock(post.tailLock);
    return !post.tailRooms.empty() && post.tailFrame + 2 >= frames.load(std::memory_order_relaxed);
}
void tail_drawn(ID3D12Resource* const* targets, uint32_t n) {
    std::lock_guard<std::mutex> lock(post.tailLock);
    for (uint32_t i = 0; i < n; ++i)
        if (std::find(post.tailRooms.begin(), post.tailRooms.end(), targets[i]) != post.tailRooms.end())
            post.tailDrawn[targets[i]] = frames.load(std::memory_order_relaxed);
}

constexpr char kVeilResample[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
SamplerState lin : register(s0);
cbuffer C : register(b0) { float4 atlas; float4 e0; float4 e1; float4 inv; float4 size; };
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
    if (p.x >= (uint)size.x || p.y >= (uint)size.y) return;
    float2 u = (p + 0.5) / size.xy, uv = u, a = u * atlas.xy;
    if (a.y < atlas.w && a.x < 2 * atlas.z) {  // a focus view: the eye's pixel it shows (remap_rows' pixel map)
        bool r = a.x >= atlas.z;
        float4 e = r ? e1 : e0;
        float2 k = r ? inv.zw : inv.xy;
        uv = (e.yz + (a - float2(e.x, 0)) * k) / atlas.xy;
    }
    dst[p] = src.SampleLevel(lin, uv, 0);
})";

// The slice probe's compare: each row's words of three copies (slice 0 before and after our dispatch, slice 1 after),
// the differing words counted (R: before != after, slice 0 != slice 1).
constexpr char kProbeCompare[] = R"(
ByteAddressBuffer A : register(t0);
ByteAddressBuffer B : register(t1);
ByteAddressBuffer C : register(t2);
RWByteAddressBuffer R : register(u0);
cbuffer K : register(b0) { uint words; uint pitch; uint rows; uint pad; };
groupshared uint ab, bc;
[numthreads(64, 1, 1)] void main(uint3 g : SV_GroupID, uint t : SV_GroupIndex) {
    if (t == 0) { ab = 0; bc = 0; }
    GroupMemoryBarrierWithGroupSync();
    for (uint w = t; w < words; w += 64) {
        uint o = g.x * pitch + w * 4, a = A.Load(o), b = B.Load(o), c = C.Load(o);
        if (a != b) InterlockedAdd(ab, 1);
        if (b != c) InterlockedAdd(bc, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (t == 0) { if (ab) R.InterlockedAdd(0, ab); if (bc) R.InterlockedAdd(4, bc); }
})";

bool post_setup() {
    if (post.ready.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(post.setupLock);  // (the game's threads come here at once)
    if (post.pso) return true;
    if (post.tried || !device) return false;
    post.tried = true;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kVeilResample, sizeof(kVeilResample) - 1, "mv12_veil", nullptr, nullptr, "main", "cs_5_0", 0,
                          0, &code, &errors))) {
        log_line("d3d12 multiview: post: our veil resample shader didn't compile: veils keep their passes single");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, ranges};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 20};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(
            rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&post.root))))
        return false;
    pd.pRootSignature = post.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&post.pso)))) return false;
    post.ready.store(true, std::memory_order_release);
    return true;
}

bool probe_setup() {
    if (post.probeReady.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(post.setupLock);
    if (post.probePso) return true;
    if (post.probeTried || !device) return false;
    post.probeTried = true;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kProbeCompare, sizeof(kProbeCompare) - 1, "mv12_probe", nullptr, nullptr, "main", "cs_5_0", 0,
                          0, &code, &errors))) {
        log_line("d3d12 multiview: post: our slice probe's shader didn't compile: no slice probe (stage 1 unchecked)");
        return false;
    }
    D3D12_ROOT_PARAMETER p[5] = {};
    for (UINT i = 0; i < 3; ++i) {
        p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[i].Descriptor = {i, 0};
    }
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[3].Descriptor = {0, 0};
    p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[4].Constants = {0, 0, 4};
    const D3D12_ROOT_SIGNATURE_DESC rd{5, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                            IID_PPV_ARGS(&post.probeRoot))))
        return false;
    pd.pRootSignature = post.probeRoot.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&post.probePso)))) return false;
    post.probeReady.store(true, std::memory_order_release);
    return true;
}

bool uav_storable(DXGI_FORMAT f) {  // (under post.lock)
    if (const auto it = post.uavStore.find(static_cast<int>(f)); it != post.uavStore.end()) return it->second;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{f};
    const bool ok = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
                    (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    post.uavStore[static_cast<int>(f)] = ok;
    return ok;
}

// The game's compute arguments back after our own dispatch (the pipeline too: it is shared with graphics).
void restore_compute(List* l, const ListState& s) {
    if (s.gamePso) psoOriginal(l, s.gamePso);
    if (!s.computeRoot) return;
    computeRootSigOriginal(l, s.computeRoot);
    for (UINT i = 0; i < 64; ++i) switch (s.computeKind[i]) {
            case 1:
                computeTableOriginal(l, i, {s.computeTables[i]});
                break;
            case 2:
                for (UINT at = 0; at < 64 && s.consts;) {
                    if (!(s.constSet[i] >> at & 1)) {
                        ++at;
                        continue;
                    }
                    UINT n = 0;
                    while (at + n < 64 && (s.constSet[i] >> (at + n) & 1)) ++n;
                    computeConstsOriginal(l, i, n, &s.consts[i * 64 + at], at);
                    at += n;
                }
                break;
            case 3:
                computeCbvOriginal(l, i, s.computeVa[i]);
                break;
            case 4:
                computeSrvOriginal(l, i, s.computeVa[i]);
                break;
            case 5:
                computeUavOriginal(l, i, s.computeVa[i]);
                break;
            default:
                break;
        }
}

// ---- focus_aa's jitter: the eye's projection jitter from the stereo vertex shader's two projections ----
//
// dxil::projection_pair finds, per vertex shader, the rows of the projection SV_Position is drawn with, of one the
// shader doesn't draw with (the game's unjittered position for its vectors), and of its view, each by eye (traced from
// SV_InstanceID & 1). Once a frame, at a stereo draw on a direct list outside a render pass whose pipeline has such a
// pair and binds that constant buffer as a root CBV, a dispatch of ours copies those rows out of the game's buffer by
// its GPU address into ours, then into our readback buffer (never a Map of the game's upload memory: AMD's
// write-combined rule). Read in frame order kProjLag frames later (the stamp says it was written), the jitter carried
// to the frame the list's draws were recorded in by the sequence's period; a jump of the view marks a cut.
// Only for a mod that asked for it (SqvfrD3D12MultiViewStart::focusAa, SQVFR_FOCUS_AA_AUTO) with the player's key.
bool aa_auto() {
    return opts.focusAa && (opts.focusAaFlags & kFocusAaAuto);
}
std::mutex projLock;
std::unordered_map<uint64_t, std::shared_ptr<const dxil::ProjectionPair>> projOfVs;  // by the VS container's hash

uint64_t vs_hash(const std::vector<uint8_t>& b) {
    uint64_t h = 1469598103934665603ull;
    for (uint8_t c : b) h = (h ^ c) * 1099511628211ull;
    return h;
}

std::shared_ptr<const dxil::ProjectionPair> projection_of(const std::vector<uint8_t>& vs) {
    const uint64_t key = vs_hash(vs);
    {
        std::lock_guard<std::mutex> lock(projLock);
        if (const auto it = projOfVs.find(key); it != projOfVs.end()) return it->second;
    }
    auto p = std::make_shared<dxil::ProjectionPair>(dxil::projection_pair(dxil::disassemble(vs.data(), vs.size())));
    std::lock_guard<std::mutex> lock(projLock);
    const auto [it, made] = projOfVs.emplace(key, p);
    if (made && projOfVs.size() <= 64) {
        if (p->found)
            logf(
                "d3d12 multiview: focus aa: vertex shader %016llx: projections found: SV_Position's rows %d,%d,%d "
                "(left) %d,%d,%d (right) and %s's %d,%d,%d / %d,%d,%d (x, y, w), view rows %d / %d, in cb space %u "
                "register %u; eyes %s (%d output(s) matched)",
                static_cast<unsigned long long>(key), p->rows[0][0][0], p->rows[0][0][1], p->rows[0][0][2],
                p->rows[1][0][0], p->rows[1][0][1], p->rows[1][0][2], p->otherName.c_str(), p->rows[0][1][0],
                p->rows[0][1][1], p->rows[0][1][2], p->rows[1][1][0], p->rows[1][1][1], p->rows[1][1][2],
                p->viewRows[0], p->viewRows[1], p->space, p->reg, p->eyeOrder.c_str(), p->candidates);
        else
            logf("d3d12 multiview: focus aa: vertex shader %016llx: no projection pair: %s",
                 static_cast<unsigned long long>(key), p->why.c_str());
    }
    return it->second;
}

std::shared_ptr<const dxil::ProjectionPair> proj_of_pipeline(ID3D12PipelineState* p) {
    if (!p) return nullptr;
    AcquireSRWLockShared(&twinLock);
    const auto it = twins.find(p);
    std::shared_ptr<const dxil::ProjectionPair> r = it != twins.end() ? it->second->proj : nullptr;
    ReleaseSRWLockShared(&twinLock);
    return r;
}

// 20 rows: [eye][drawn x, y, w, plain x, y, w, view 0-3] (10 an eye), then the stamp.
constexpr char kProjCopyCs[] = R"(
cbuffer G : register(b0) { float4 rows[4096]; };
cbuffer I : register(b1) { uint4 idx[5]; uint4 stamp; };
RWByteAddressBuffer o : register(u0);
[numthreads(32, 1, 1)] void main(uint i : SV_GroupThreadID) {
    if (i < 20) o.Store4(i * 16, asuint(rows[idx[i >> 2][i & 3]]));
    else if (i == 20) o.Store4(320, stamp);
}
)";
constexpr uint32_t kProjSlots = 16, kProjBytes = 512, kProjLag = 3, kProjStampAt = 320;

struct ProjCap {
    std::mutex setupLock;
    ID3D12Device* device = nullptr;  // (identity: the session's device the objects below were made on)
    bool tried = false;
    std::atomic<bool> ready{false};
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> buffer, readback;  // default (UAV) and readback, kProjSlots x kProjBytes
    const uint8_t* mapped = nullptr;          // our readback buffer, mapped for the session (ours, not the game's)
    std::atomic<uint64_t> lastFrame{0};       // the frame (+1) a copy was recorded for
    std::atomic<uint64_t> triedFrame{0};      // the frame (+1) the draws below were looked at in
    std::atomic<uint32_t> tries{0};           // ... draws looked at without a copy
    std::mutex seqLock;                       // what follows
    uint64_t slotFrame[kProjSlots] = {};      // the frame each slot holds (+1), 0: none or read
    bool slotView[kProjSlots] = {};           // ... with its view rows
    JitterSequence seq[2];
    OffsetJitter offsets;  // both eyes' drawn offset terms, frame by frame (the jitter's source)
    float lastView[2][4][4] = {};
    uint64_t lastViewFrame[2] = {};
    std::deque<uint64_t> cuts;  // frames (+1) a view jumped in (either eye)
    uint64_t cutTaken[2] = {};  // the last cut each eye's focus_aa reset for
    uint64_t logged = 0;        // diagnostic lines written (focus_aa_jitter_log)
    bool nonZero = false;
    std::string why = "no frame read yet";  // why the jitter is 0, when it is
} proj;

// The objects above are the session device's: a new device (a new session) makes them again.
void proj_reset_for(ID3D12Device* d) {
    std::lock_guard<std::mutex> lock(proj.setupLock);
    if (proj.device == d) return;
    if (proj.readback && proj.mapped) proj.readback->Unmap(0, nullptr);
    if (proj.buffer) bury(std::move(proj.buffer));
    if (proj.readback) bury(std::move(proj.readback));
    proj.mapped = nullptr;
    proj.root.Reset();
    proj.pso.Reset();
    proj.tried = false;
    proj.ready.store(false);
    proj.device = d;
    std::lock_guard<std::mutex> seq(proj.seqLock);
    std::fill(std::begin(proj.slotFrame), std::end(proj.slotFrame), 0);
    proj.seq[0].v.clear(), proj.seq[1].v.clear();
    proj.offsets.v.clear();
    proj.lastViewFrame[0] = proj.lastViewFrame[1] = 0;
    proj.cuts.clear();
    proj.cutTaken[0] = proj.cutTaken[1] = 0;
}

bool proj_setup() {
    if (proj.ready.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(proj.setupLock);
    if (proj.tried) return proj.ready.load();
    proj.tried = true;
    if (!device) return false;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, 24};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           uint64_t(kProjSlots) * kProjBytes,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    void* m = nullptr;
    bool ok = SUCCEEDED(D3DCompile(kProjCopyCs, sizeof(kProjCopyCs) - 1, "mv12_proj", nullptr, nullptr, "main",
                                   "cs_5_0", 0, 0, &code, &errors)) &&
              SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
              SUCCEEDED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&proj.root)));
    if (ok) {
        pd.pRootSignature = proj.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ok = SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&proj.pso))) &&
             SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&proj.buffer)));
    }
    if (ok) {
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ok = SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&proj.readback))) &&
             SUCCEEDED(proj.readback->Map(0, nullptr, &m));
    }
    if (!ok) {
        logf("d3d12 multiview: focus aa: the projections' copy not made (shader, root signature or buffers): jitter 0");
        return false;
    }
    proj.mapped = static_cast<const uint8_t*>(m);
    proj.ready.store(true, std::memory_order_release);
    return true;
}

// At a stereo draw (once a frame): the projections' rows copied out of the game's constant buffer by address.
void proj_capture(List* l, ListState& s) {
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    s.projFrame = f;  // (the frame this list's draws are recorded in: the jitter focus_aa takes is this frame's)
    uint64_t last = proj.lastFrame.load(std::memory_order_relaxed);
    if (last == f) return;
    if (proj.triedFrame.exchange(f, std::memory_order_relaxed) != f) proj.tries.store(0, std::memory_order_relaxed);
    if (proj.tries.fetch_add(1, std::memory_order_relaxed) > 64) return;  // (a frame's budget of draws looked at)
    if (s.renderPass || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (say(kSayFocusAaPass, 2))
            logf(
                "d3d12 multiview: focus aa: a stereo draw %s: the projections not copied there (a later draw this "
                "frame, else this frame's jitter carried from the sequence)",
                s.renderPass ? "inside a render pass" : "on a list that isn't a direct one");
        return;
    }
    const std::shared_ptr<const dxil::ProjectionPair> pair = proj_of_pipeline(s.gamePso);
    if (!pair || !pair->found || !s.gfxRoot) return;
    const std::shared_ptr<const RootShape> shape = shape_of(s.gfxRoot);
    if (!shape) return;
    int index = -1;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i)
        if (shape->params[i].rootCbv && shape->params[i].cbvReg == pair->reg &&
            shape->params[i].cbvSpace == pair->space)
            index = static_cast<int>(i);
    if (index < 0 || !s.gfxCbv[index]) {
        if (say(kSayFocusAaProj, 2))
            logf(
                "d3d12 multiview: focus aa: the projections' constant buffer (space %u register %u) %s: not read "
                "(jitter 0)",
                pair->space, pair->reg, index < 0 ? "not a root CBV (a table)" : "not bound yet at this draw");
        return;
    }
    if (!proj.lastFrame.compare_exchange_strong(last, f)) return;  // (another thread took this frame)
    if (!proj_setup()) return;
    const uint32_t slot = static_cast<uint32_t>(f % kProjSlots);
    const bool withView = pair->viewRows[0] == 4 && pair->viewRows[1] == 4;
    {
        std::lock_guard<std::mutex> lock(proj.seqLock);
        proj.slotFrame[slot] = f;
        proj.slotView[slot] = withView;
    }
    uint32_t k[24] = {};
    for (int eye = 0; eye < 2; ++eye) {
        for (int which = 0; which < 2; ++which)
            for (int c = 0; c < 3; ++c) k[eye * 10 + which * 3 + c] = static_cast<uint32_t>(pair->rows[eye][which][c]);
        for (int r = 0; r < 4; ++r)
            k[eye * 10 + 6 + r] = static_cast<uint32_t>(withView ? pair->view[eye][r] : pair->rows[eye][0][0]);
    }
    k[20] = static_cast<uint32_t>(f), k[21] = static_cast<uint32_t>(f >> 32), k[22] = 0x51564652u;
    Own own;
    l->SetPipelineState(proj.pso.Get());
    l->SetComputeRootSignature(proj.root.Get());
    l->SetComputeRootConstantBufferView(0, s.gfxCbv[index]);
    l->SetComputeRoot32BitConstants(1, 24, k, 0);
    l->SetComputeRootUnorderedAccessView(2, proj.buffer->GetGPUVirtualAddress() + uint64_t(slot) * kProjBytes);
    l->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {proj.buffer.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    l->CopyBufferRegion(proj.readback.Get(), uint64_t(slot) * kProjBytes, proj.buffer.Get(),
                        uint64_t(slot) * kProjBytes, kProjBytes);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    l->ResourceBarrier(1, &b);
    restore_compute(l, s);
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
}

// Each frame: the slots written at least kProjLag frames ago read in frame order (their stamp checked), the jitter
// derived per eye, a jump of the view noted as a cut.
void proj_read(const Geometry& g) {
    if (!proj.ready.load(std::memory_order_acquire) || !proj.mapped || !g.eyeW || !g.eyeH) return;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    std::lock_guard<std::mutex> lock(proj.seqLock);
    for (const uint32_t slot : slots_in_frame_order(proj.slotFrame, now, kProjLag)) {
        const uint64_t f = proj.slotFrame[slot];
        const uint8_t* p = proj.mapped + uint64_t(slot) * kProjBytes;
        uint32_t stamp[4];
        std::memcpy(stamp, p + kProjStampAt, 16);
        if ((uint64_t(stamp[1]) << 32 | stamp[0]) != f || stamp[2] != 0x51564652u) {
            if (f + kProjSlots <= now) proj.slotFrame[slot] = 0;  // (never written: given up)
            continue;
        }
        proj.slotFrame[slot] = 0;
        // The jitter from the drawn projections' offset terms (d3d12_multiview_logic.h OffsetJitter): x by the eye
        // pair, y less the mean over the sequence's period; both eyes are told the same.
        JitterRows rows[2];
        float off[2][2] = {};
        bool offOk = true;
        for (int eye = 0; eye < 2; ++eye) {
            for (int which = 0; which < 2; ++which)
                for (int c = 0; c < 3; ++c)
                    std::memcpy(which ? rows[eye].plain[c] : rows[eye].drawn[c], p + (eye * 10 + which * 3 + c) * 16,
                                16);
            offOk = projection_offsets(rows[eye].drawn, off[eye]) && offOk;
        }
        float px[2] = {}, xGap = 0;
        bool subPixel = false;
        if (offOk) {
            proj.offsets.add(f, off[0][0], off[1][0], (off[0][1] + off[1][1]) * 0.5f);
            float j[2];
            if (proj.offsets.ndc(f, j, &xGap)) {
                ndc_to_eye_px(j, static_cast<float>(g.eyeW), static_cast<float>(g.eyeH), px);
                subPixel = std::fabs(px[0]) <= 1.0f && std::fabs(px[1]) <= 1.0f;
                proj.why = subPixel ? "" : "the offsets' change is more than a pixel";
            } else {
                proj.why = "no period in the projections' offset terms yet";
            }
        } else {
            proj.why = "the projections' w rows hold no term";
        }
        if (subPixel) {
            for (int eye = 0; eye < 2; ++eye) proj.seq[eye].add(f, px[0], px[1]);
            proj.nonZero = proj.nonZero || px[0] != 0 || px[1] != 0;
            if (say(kSayFocusAaBaseline, 1))
                logf(
                    "d3d12 multiview: focus aa: jitter from the drawn projections' offset terms: period %zu frames; x "
                    "by the eye pair (a per-eye running mean would differ by %.4f eye px: the sequence's own mean, or "
                    "fields of view that don't mirror), y less its mean over the period",
                    proj.offsets.period(), xGap * g.eyeW * 0.5f);
        } else if (offOk && proj.offsets.period()) {
            proj.seq[0].v.clear(), proj.seq[1].v.clear();
        }
        for (int eye = 0; eye < 2; ++eye) {
            const JitterRows& r = rows[eye];
            bool cut = false;
            if (proj.slotView[slot]) {
                float view[4][4];
                std::memcpy(view, p + (eye * 10 + 6) * 16, sizeof(view));
                cut =
                    proj.lastViewFrame[eye] && proj.lastViewFrame[eye] + 1 == f && view_jump(proj.lastView[eye], view);
                std::memcpy(proj.lastView[eye], view, sizeof(view));
                proj.lastViewFrame[eye] = f;
                if (cut) {
                    if (proj.cuts.empty() || proj.cuts.back() != f) proj.cuts.push_back(f);
                    while (proj.cuts.size() > 16) proj.cuts.pop_front();
                    if (say(kSayFocusAaCut, 8))
                        logf("d3d12 multiview: focus aa: the view jumped in frame %llu (eye %d): a cut, history reset",
                             static_cast<unsigned long long>(f - 1), eye);
                }
            }
            if (opts.focusAaJitterLog && proj.logged < 600) {
                ++proj.logged;
                logf(
                    "d3d12 multiview: focus aa: jitter frame %llu eye %d: drawn x %g %g %g %g y %g %g %g %g w %g %g %g "
                    "%g; plain x %g %g %g %g y %g %g %g %g w %g %g %g %g -> %.4f, %.4f px (from the offsets; x pair "
                    "less "
                    "running mean %.4f px)%s%s",
                    static_cast<unsigned long long>(f - 1), eye, r.drawn[0][0], r.drawn[0][1], r.drawn[0][2],
                    r.drawn[0][3], r.drawn[1][0], r.drawn[1][1], r.drawn[1][2], r.drawn[1][3], r.drawn[2][0],
                    r.drawn[2][1], r.drawn[2][2], r.drawn[2][3], r.plain[0][0], r.plain[0][1], r.plain[0][2],
                    r.plain[0][3], r.plain[1][0], r.plain[1][1], r.plain[1][2], r.plain[1][3], r.plain[2][0],
                    r.plain[2][1], r.plain[2][2], r.plain[2][3], px[0], px[1], xGap * g.eyeW * 0.5f,
                    subPixel ? "" : " (not a sub-pixel jitter: not used)", cut ? " (a cut)" : "");
            }
        }
    }
}

// The jitter (eye pixels) of `frame` (+1, as proj_capture counts) for `eye`; false (0, 0) with why. `cut`: the view
// jumped since this eye's last reset for one (read kProjLag frames late: the history goes that much after the cut).
bool proj_jitter(int eye, uint64_t frame, float (&out)[2], bool& cut, std::string& why) {
    out[0] = out[1] = 0;
    std::lock_guard<std::mutex> lock(proj.seqLock);
    cut = !proj.cuts.empty() && proj.cuts.back() > proj.cutTaken[eye] && proj.cuts.back() <= frame;
    if (cut) proj.cutTaken[eye] = proj.cuts.back();  // (once per cut and eye: the history goes once)
    if (!proj.nonZero && proj.seq[eye].v.size() >= 16) {
        why = "the drawn projections' offset terms don't change from frame to frame (no jitter drawn)";
        return false;
    }
    if (proj.seq[eye].at(frame, out)) return true;
    why = proj.seq[eye].v.empty() ? proj.why : "no period in the jitter sequence yet";
    return false;
}

// After our own work in the game's list (focus_aa's dispatches): the game's heaps, compute arguments, pipeline and
// graphics tables put back (D3D12 drops a list's tables when its heaps change).
void restore_after_ours(List* l, ListState& s) {
    Own own;
    if (s.heapN) {
        ID3D12DescriptorHeap* h[2] = {s.heaps[0], s.heaps[1]};
        l->SetDescriptorHeaps(s.heapN, h);
    }
    restore_compute(l, s);
    for (UINT i = 0; i < 64; ++i)
        if (s.gfxTables[i]) l->SetGraphicsRootDescriptorTable(i, {s.gfxTables[i]});
    s.boundTwin = nullptr;
}

// The upscaler inputs a list copies out of room textures (colour, depth, vectors by format), and the copy of its
// output back into a room texture: focus_aa there, on each eye the output holds. True: our result went into slice 1
// of that room now (the caller marks slice 1 fresh).
int aa_input_kind(DXGI_FORMAT f) {
    switch (format_family(f)) {
        case DXGI_FORMAT_R32_TYPELESS:
            return 1;
        case DXGI_FORMAT_R16G16_TYPELESS:
            return 2;
        default:
            break;
    }
    switch (f) {
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT:
            return 1;
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT:
            return 2;
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            return 0;
        default:
            return -1;
    }
}
void aa_not_run(int eye, const char* why) {
    aa_count(why);
    if (say(kSayFocusAaNotRun, 16)) logf("d3d12 multiview: focus aa: eye %d not run: %s", eye, why);
}
// focus_aa's trigger sites (the per-second line counts each): after the game's upscaler call (armed by the mod's
// observer: the next command recorded on that list), the game's copy of its upscaler output into a room texture, and
// the first draw after the upscaler inputs' copies (no hook of the mod's: an upscaler is compute, the post after it
// draws).
enum AaSite : int { kAaSiteAfterUpscaler = 0, kAaSiteOutputCopy, kAaSiteFirstDraw, kAaSiteFinalPass, kAaSites };
constexpr const char* kAaSiteNames[kAaSites] = {"after the game's upscaler call", "the game's output copy into a room",
                                                "the first draw after its inputs' copies",
                                                "the final pass (on the rooms themselves)"};
std::atomic<uint64_t> aaSiteSeen[kAaSites] = {}, aaSiteDone[kAaSites] = {};
// The room texture each kind of upscaler input (colour, depth, vectors) was last copied out of (aa_note_copy), for the
// inputs taken from the rooms themselves (aa_room_pick). Identity only; checked with room_of at each use.
std::atomic<ID3D12Resource*> aaKindRoom[3] = {};
std::atomic<uint64_t> aaRanFrame[2] = {};  // the frame (+1) each eye's focus view last ran in (once a frame, any list)
bool closed_state(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out);
bool closed_state_exact(ID3D12Resource* r, UINT sub, const void* ours, D3D12_RESOURCE_STATES& out, const char*& why);
bool state_in_list(const ListState& s, ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out);

// The room texture of an input kind (0 colour, 1 depth, 2 vectors) when no copy of the game's names one: the room the
// game last copied that kind out of, else the only single-sample room of that kind's formats (aa_input_kind). Null
// (`why`) when neither: never a guess among several.
ID3D12Resource* aa_room_pick(int kind, const char*& why) {
    if (ID3D12Resource* r = aaKindRoom[kind].load(std::memory_order_relaxed); r && room_of(r)) return why = "", r;
    ID3D12Resource* found = nullptr;
    int n = 0;
    AcquireSRWLockShared(&roomLock);
    for (const auto& [r, info] : rooms)
        if (info.samples == 1 && aa_input_kind(info.format) == kind && ++n == 1) found = r;
    ReleaseSRWLockShared(&roomLock);
    if (n == 1) return why = "", found;
    why = n ? "several room textures of that kind's formats, none named by a copy of the game's"
            : "no room texture of that kind's formats";
    return nullptr;
}

// focus_aa's work queued at its trigger (aa_run): what the trigger saw, run in our deferred list right after the
// game's whole submission (aa_deferred), the rooms' states from that queue's book (StateBook).
struct AaJob {
    const void* gameList = nullptr;  // (identity only) the list the trigger was seen on
    int eye = 0;
    ID3D12Resource* in[3] = {};  // the room textures: colour, depth, vectors
    ID3D12Resource* target = nullptr;
    float jitter[2] = {}, motionScale[2] = {1, 1};
    int32_t flags = 0;
    bool exactOnly = false;
    int site = 0;
    ID3D12Resource* exposure = nullptr;  // the game's exposure (the mod's trigger told it), copied in our list
    uint64_t frame = 0;
    size_t writeMark = 0;  // the trigger's list's room writes before the trigger
    uint64_t gen = 0;      // the list's recording it was queued in (ListState::recordGen)
    bool submitted = false;
    uint64_t submitSeq = 0;                     // the submission its list was in (aaSubmitSeq)
    std::vector<ID3D12Resource*> writtenAfter;  // rooms its list wrote after the trigger
    std::vector<ListState::RoomWriteInfo> writtenAfterInfo;  // ... by what
};
std::mutex aaJobLock;
std::vector<AaJob> aaJobs;  // under aaJobLock
std::atomic<uint32_t> aaJobCount{0};
std::atomic<uint64_t> aaSpliced{0}, aaSpliceDropped{0};  // focus views done in the deferred list, dropped
std::atomic<uint64_t> aaDeferredLists{0}, aaFinalsDone{0}, aaFinalsRefused{0};
std::atomic<uint64_t> aaShownAa[2] = {}, aaShownPlain[2] = {};  // final passes whose focus view was AA'd / plain
void aa_shown(bool left, bool right) {
    (left ? aaShownAa : aaShownPlain)[0].fetch_add(1, std::memory_order_relaxed);
    (right ? aaShownAa : aaShownPlain)[1].fetch_add(1, std::memory_order_relaxed);
}
void aa_queue(const AaJob& j) {
    std::lock_guard<std::mutex> lock(aaJobLock);
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    for (auto it = aaJobs.begin(); it != aaJobs.end();)  // (never submitted within 8 frames: dropped)
        if (it->frame + 8 < now || (it->gameList == j.gameList && it->eye == j.eye)) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count(it->frame + 8 < now ? "queued focus AA work dropped: its list wasn't submitted within 8 frames"
                                         : "queued focus AA work dropped: its list recorded the trigger again before a "
                                           "final pass drawn again ran it");
            it = aaJobs.erase(it);
        } else {
            ++it;
        }
    aaJobs.push_back(j);
    aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
}
// A room texture let go (a resize): work queued with it goes (counted), never run on a freed resource.
void aa_forget_jobs(const void* resource) {
    if (!aaJobCount.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaJobs.begin(); it != aaJobs.end();)
        if (it->target == resource || it->in[0] == resource || it->in[1] == resource || it->in[2] == resource) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("queued focus AA work dropped: a room texture it needs was let go");
            it = aaJobs.erase(it);
        } else {
            ++it;
        }
    aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
}
// An eye's work queued this frame and not run yet.
bool aa_job_pending(int eye, uint64_t frame) {
    if (!aaJobCount.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (const AaJob& j : aaJobs)
        if (j.eye == eye && j.frame == frame) return true;
    return false;
}

// A list reset before it was submitted: its jobs go (counted).
void aa_drop_jobs(const void* list) {
    if (!aaJobCount.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaJobs.begin(); it != aaJobs.end();)
        if (it->gameList == list && !it->submitted) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("focus work dropped: its list was reset (or its capture refused) before it was submitted");
            it = aaJobs.erase(it);
        } else {
            ++it;
        }
    aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
}

// focus_aa for `eye` on `l`, its inputs `in` (traced to their room textures), the result into `out`'s slice 1 when it
// is a room texture (`outState` its state now, -1: as this list's barriers left it), else into the room texture the
// colour input came from (the final pass reads that slice 1 while the post chain is off), in the state this list's
// barriers left it in (never another). Once per eye and list; the game's state put back after.
int aa_run(List* l, ListState& s, int eye, ID3D12Resource* const (&in)[3], ID3D12Resource* out, int32_t outState,
           int site, const ListState::AaArm* arm = nullptr) {
    if (s.aaRan[eye]) return aa_count("already run on this list"), 0;
    s.aaRan[eye] = true;
    s.aaArm[eye].on = false;
    aaSiteSeen[site].fetch_add(1, std::memory_order_relaxed);
    const uint64_t frameNow = frames.load(std::memory_order_relaxed) + 1;
    if (aaRanFrame[eye].load(std::memory_order_relaxed) == frameNow)
        return aa_count("already run this frame (another list)"), 0;
    if (aa_job_pending(eye, frameNow)) return aa_count("already queued this frame (another list)"), 0;
    FocusAaInputs a;
    a.list = l;
    a.eye = eye;
    a.colour = in[0], a.depth = in[1], a.motion = in[2];
    // An input that traces to no room texture (the game made it by a pass, as ACE's vectors): the room of its kind.
    ID3D12Resource** slots[3] = {&a.colour, &a.depth, &a.motion};
    for (int k = 0; k < 3; ++k) {
        FocusSource t;
        if (*slots[k] && focus_source(l, *slots[k], t)) continue;
        const char* why = "";
        ID3D12Resource* r = aa_room_pick(k, why);
        if (!r) {
            static const char* kKind[3] = {"colour", "depth", "vectors"};
            char t2[200];
            std::snprintf(t2, sizeof(t2), "its %s traces to no room texture and none was picked: %s", kKind[k], why);
            aa_not_run(eye, t2);
            return 0;
        }
        if (say(kSayFocusAaRoomPick, 6))
            logf("d3d12 multiview: focus aa: eye %d's %s taken from room texture %p itself (fmt %d) at %s", eye,
                 k == 0   ? "colour"
                 : k == 1 ? "depth"
                          : "vectors",
                 static_cast<void*>(r), static_cast<int>(real_desc(r).Format), kAaSiteNames[site]);
        *slots[k] = r;
    }
    a.gameOutput = out;
    a.gameOutputState = outState;
    if (!out || !room_of(out)) {
        FocusSource cs;
        if (!focus_source(l, a.colour, cs) || !cs.room) {
            aa_not_run(eye, "the colour input traces to no room texture to hand the result back into");
            return 0;
        }
        a.gameOutput = cs.room;
        a.gameOutputState = -1;
        if (say(kSayFocusAaTarget, 2))
            logf(
                "d3d12 multiview: focus aa: eye %d: the game's upscaler output %p isn't a room texture: the result "
                "goes into the scene colour's slice 1 (room texture %p, which the final pass reads with the post "
                "chain off) at %s",
                eye, static_cast<void*>(out), static_cast<void*>(cs.room), kAaSiteNames[site]);
    }
    a.flags = opts.focusAaFlags & (kFocusAaHdr | kFocusAaDepthInverted);
    a.motionScale[0] = opts.focusAaMotionScale[0], a.motionScale[1] = opts.focusAaMotionScale[1];
    a.exactOnly = site == kAaSiteFinalPass;  // (its inputs are moved by other lists: exact states only)
    bool cut = false;
    std::string jwhy;
    const uint64_t frame = s.projFrame ? s.projFrame : frames.load(std::memory_order_relaxed) + 1;
    const bool measured = proj_jitter(eye, frame, a.jitter, cut, jwhy);
    if (arm && arm->hasTold) {  // the jitter the mod told (its game's own), the measured one its cross-check
        static std::atomic<uint32_t> told{0};
        if (told.fetch_add(1) % 600 == 0)
            logf(
                "d3d12 multiview: focus aa: focus view %d jitter: told %.4f,%.4f eye px, measured %s%.4f,%.4f (the "
                "told one used)",
                eye, arm->told[0], arm->told[1], measured ? "" : "(none: ", a.jitter[0], a.jitter[1]);
        a.jitter[0] = arm->told[0], a.jitter[1] = arm->told[1];
    } else if (!measured && say(kSayFocusAaJitter, 4)) {
        logf("d3d12 multiview: focus aa: focus view %d gets jitter 0: %s", eye, jwhy.c_str());
    }
    if (cut) a.flags |= kFocusAaReset;
    // Queued: it runs in focus_aa's deferred list, recorded and submitted right after the game's whole
    // ExecuteCommandLists that holds this list and its final pass, every room's state then the explicit barriers of
    // the lists submitted on that queue left (aa_deferred). Nothing of ours is recorded in the game's list.
    AaJob j;
    j.gameList = l;
    j.eye = eye;
    for (int k = 0; k < 3; ++k) {
        FocusSource rs;
        if (!focus_source(l, *slots[k], rs) || !rs.room) {
            aa_not_run(eye, "an input lost its room texture");
            return 0;
        }
        j.in[k] = rs.room;
    }
    j.target = a.gameOutput;
    j.jitter[0] = a.jitter[0], j.jitter[1] = a.jitter[1];
    j.flags = a.flags;
    j.motionScale[0] = a.motionScale[0], j.motionScale[1] = a.motionScale[1];
    j.exactOnly = true;
    j.site = site;
    j.frame = frameNow;
    j.writeMark = s.roomWrites.size();
    j.gen = s.recordGen;
    j.exposure = arm ? arm->exposure : nullptr;
    for (int k = 0; k < 3; ++k) aaRoleRoom[k].store(j.in[k], std::memory_order_relaxed);
    if (s.roomWritesFull) {
        aa_not_run(eye, "its list's room writes overflowed (not followed exactly)");
        return 0;
    }
    aa_queue(j);  // (aaRanFrame set when it runs: a dropped job leaves the frame to another trigger)
    return 2;
}

// An armed eye run at the game's next draw (before it), on that list: never at its barriers, heaps, root signatures,
// dispatches or copies, which Streamline's state restore records before its evaluate call returns. Other commands
// pass (draw false).
void aa_fire(List* l, bool draw) {
    if (!draw || !aa_auto()) return;
    ListState& s = state_of(l);
    if (!(s.aaArm[0].on || s.aaArm[1].on) || s.renderPass || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    for (int eye = 0; eye < 2; ++eye) {
        ListState::AaArm& m = s.aaArm[eye];
        if (!m.on) continue;
        const ListState::AaArm armed = m;
        const uint64_t timed = prof_begin(l, s);
        aa_run(l, s, eye, armed.in, armed.out, -1, armed.site, &armed);
        prof::end(l, timed, prof::kAaInputs);
    }
}
// The list closes with an eye still armed (no draw after its trigger): declined that frame, nothing of ours runs.
std::atomic<uint64_t> aaClosedArmed{0};
void aa_close(List* l) {
    if (!aa_auto()) return;
    ListState& s = state_of(l);
    for (int eye = 0; eye < 2; ++eye) {
        ListState::AaArm& m = s.aaArm[eye];
        if (!m.on) continue;
        m.on = false;
        aaClosedArmed.fetch_add(1, std::memory_order_relaxed);
        if (say(kSayFocusAaNoDraw, 8))
            logf(
                "d3d12 multiview: focus aa: eye %d declined this frame: armed (%s) but its list closed with no draw "
                "after it (nothing of ours runs, FSR neither)",
                eye, kAaSiteNames[m.site]);
    }
}

// The final pass (found every frame; its colour input is the scene colour room): FSR mode (no upscaler of the mod's)
// runs each eye not run yet this frame on the rooms themselves, before our redraw of the final pass reads slice 1.
// It needs no copy of the game's: ACE's vectors are made by a pass, so the first-draw trigger never armed.
void aa_final_site(List* l, ListState& s, ID3D12Resource* colour) {
    if (!aa_auto() || (opts.focusAaFlags & kFocusAaModUpscaler)) return;
    if (!colour || !room_of(colour) || s.renderPass || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        aaSiteSeen[kAaSiteFinalPass].fetch_add(1, std::memory_order_relaxed);
        aa_count(!colour || !room_of(colour) ? "the final pass's colour input isn't a room texture"
                 : s.renderPass              ? "the final pass is inside a render pass"
                                             : "the final pass is on a list that isn't a direct one");
        return;
    }
    for (int eye = 0; eye < 2; ++eye) {
        const char* why = "";
        ID3D12Resource* const in[3] = {colour, aa_room_pick(1, why), aa_room_pick(2, why)};
        if (!in[1] || !in[2]) {
            aaSiteSeen[kAaSiteFinalPass].fetch_add(1, std::memory_order_relaxed);
            char t[200];
            std::snprintf(t, sizeof(t), "at the final pass: no room texture for its %s (%s)",
                          in[1] ? "vectors" : "depth", why);
            aa_not_run(eye, t);
            continue;
        }
        aa_run(l, s, eye, in, colour, -1, kAaSiteFinalPass);
    }
}

// Why focus views weren't done, by reason (every exit of the triggers and of focus_aa counts here: the say-limited
// lines stop after a few, this doesn't); printed and cleared once a second with the trigger sites.
std::mutex aaWhyLock;
std::vector<std::pair<std::string, uint64_t>> aaWhy;  // under aaWhyLock (a handful of reasons)
void aa_count(const char* why) {
    std::lock_guard<std::mutex> lock(aaWhyLock);
    for (auto& [w, n] : aaWhy)
        if (w == why) return void(++n);
    if (aaWhy.size() < 32) aaWhy.emplace_back(why, 1);
}

// Once a second while focus_aa triggers itself: which trigger sites were seen (and done), none included.
void depth_check_log();
void camera_log();
void aa_sites_log() {
    if (log_debug()) depth_check_log();
    camera_log();
    static uint64_t lastSeen[kAaSites] = {}, lastDone[kAaSites] = {};
    uint64_t seen[kAaSites], done[kAaSites], any = 0;
    for (int i = 0; i < kAaSites; ++i) {
        seen[i] = aaSiteSeen[i].load(std::memory_order_relaxed) - lastSeen[i];
        done[i] = aaSiteDone[i].load(std::memory_order_relaxed) - lastDone[i];
        lastSeen[i] += seen[i], lastDone[i] += done[i];
        any += seen[i];
    }
    static uint64_t lastClosed = 0, lastSpliced = 0, lastDropped = 0, lastLists = 0, lastFinals = 0, lastRefused = 0,
                    lastCalls = 0, lastTicks = 0;
    const uint64_t deferredLists = aaDeferredLists.load(std::memory_order_relaxed) - lastLists;
    const uint64_t finals = aaFinalsDone.load(std::memory_order_relaxed) - lastFinals;
    const uint64_t refused = aaFinalsRefused.load(std::memory_order_relaxed) - lastRefused;
    const uint64_t calls = aaStateCalls.load(std::memory_order_relaxed) - lastCalls;
    const uint64_t stateTicks = aaStateTicks.load(std::memory_order_relaxed) - lastTicks;
    static uint64_t lastDeferredTicks = 0;
    const uint64_t deferredTicks = aaDeferredTicksNow() - lastDeferredTicks;
    lastDeferredTicks += deferredTicks;
    static uint64_t lastBookTicks = 0;
    const uint64_t bookTicks = aaBookTicksNow() - lastBookTicks;
    lastBookTicks += bookTicks;
    lastLists += deferredLists, lastFinals += finals, lastRefused += refused, lastCalls += calls,
        lastTicks += stateTicks;
    const uint64_t closed = aaClosedArmed.load(std::memory_order_relaxed) - lastClosed;
    lastClosed += closed;
    const uint64_t spliced = aaSpliced.load(std::memory_order_relaxed) - lastSpliced;
    const uint64_t dropped = aaSpliceDropped.load(std::memory_order_relaxed) - lastDropped;
    lastSpliced += spliced, lastDropped += dropped;
    static uint64_t lastAa[2] = {}, lastPlain[2] = {};
    uint64_t shownAa[2], shownPlain[2];
    for (int e = 0; e < 2; ++e) {
        shownAa[e] = aaShownAa[e].load(std::memory_order_relaxed) - lastAa[e];
        shownPlain[e] = aaShownPlain[e].load(std::memory_order_relaxed) - lastPlain[e];
        lastAa[e] += shownAa[e], lastPlain[e] += shownPlain[e];
    }
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    logf(
        "d3d12 multiview: focus aa: last second trigger sites (seen / done): %s %llu / %llu, %s %llu / %llu, %s %llu / "
        "%llu, %s %llu / %llu; armed but no draw before the list closed %llu; deferred lists %llu (focus views %llu, "
        "dropped %llu; final pass drawn again %llu, not %llu; %.3f ms on the submitting thread, %.3f of it the book "
        "and checks); state hooks %llu "
        "calls %.3f ms; focus images AA'd / plain: left %llu / %llu, right %llu / %llu%s",
        kAaSiteNames[0], u(seen[0]), u(done[0]), kAaSiteNames[1], u(seen[1]), u(done[1]), kAaSiteNames[2], u(seen[2]),
        u(done[2]), kAaSiteNames[3], u(seen[3]), u(done[3]), u(closed), u(deferredLists), u(spliced), u(dropped),
        u(finals), u(refused), ms(deferredTicks), ms(bookTicks), u(calls), ms(stateTicks), u(shownAa[0]),
        u(shownPlain[0]), u(shownAa[1]), u(shownPlain[1]),
        any || closed ? "" : "; NO trigger site seen (the focus views keep the drawn scene)");
    std::vector<std::pair<std::string, uint64_t>> why;
    {
        std::lock_guard<std::mutex> lock(aaWhyLock);
        why.swap(aaWhy);
    }
    if (!why.empty()) {
        std::string t;
        for (const auto& [w, n] : why) t += (t.empty() ? "" : "; ") + w + " " + std::to_string(n);
        logf("d3d12 multiview: focus aa: last second not done, by reason: %s", t.c_str());
    }
}

int aa_arm(const FocusAaInputs& in) {
    if (!aa_auto() || !in.list || in.eye < 0 || in.eye > 1 || !in.colour || !in.depth || !in.motion || ownCalls ||
        in.list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return 0;
    ListState& s = state_of(in.list);
    if (s.aaRan[in.eye]) return 0;
    ListState::AaArm& m = s.aaArm[in.eye];
    m.on = true;
    m.site = kAaSiteAfterUpscaler;
    m.in[0] = in.colour, m.in[1] = in.depth, m.in[2] = in.motion;
    m.out = in.gameOutput;
    m.hasTold = in.jitter[0] != 0 || in.jitter[1] != 0;
    m.told[0] = in.jitter[0], m.told[1] = in.jitter[1];
    m.exposure = in.exposure;
    return 1;
}

bool aa_note_copy(List* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, const D3D12_TEXTURE_COPY_LOCATION* src,
                  const D3D12_BOX* box, bool fromRoom, bool intoRoom) {
    if (!aa_auto() || fromRoom == intoRoom || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    Geometry g;
    if (!geometry_now(g) || !g.eyeW) return false;
    ListState& s = state_of(l);
    if (fromRoom) {  // an input: its eyes by the box it took (none: the whole double-wide texture, both)
        const D3D12_RESOURCE_DESC dd = real_desc(dst->pResource);
        AaCopy c;
        c.dst = dst->pResource;
        c.kind = aa_input_kind(dd.Format);
        c.w = static_cast<uint32_t>(dd.Width), c.h = dd.Height;
        c.eyes = !box ? 3 : box->left >= g.eyeW ? 2 : box->right <= g.eyeW ? 1 : 3;
        if (c.kind < 0) return false;
        aaKindRoom[c.kind].store(src->pResource, std::memory_order_relaxed);
        if (s.aaCopies.size() >= 64) s.aaCopies.erase(s.aaCopies.begin());
        s.aaCopies.push_back(c);
        // An eye's inputs complete: armed for the first draw after them (unless the mod's observer arms it first).
        for (int eye = 0; eye < 2; ++eye) {
            if (s.aaRan[eye] || s.aaArm[eye].on) continue;
            const void* in[3];
            std::string why;
            if (!aa_pick(s.aaCopies, eye, nullptr, 0, 0, in, why)) continue;
            ListState::AaArm& m = s.aaArm[eye];
            m.on = true;
            m.site = kAaSiteFirstDraw;
            for (int i = 0; i < 3; ++i) m.in[i] = static_cast<ID3D12Resource*>(const_cast<void*>(in[i]));
            m.out = nullptr;
        }
        return false;
    }
    // The output back into a room texture: the eyes it covers (a whole double-wide copy: both).
    const D3D12_RESOURCE_DESC od = real_desc(src->pResource);
    const uint32_t w = box ? box->right - box->left : static_cast<uint32_t>(od.Width);
    const uint8_t eyes = w >= 2 * g.eyeW ? 3 : x >= g.eyeW ? 2 : 1;
    bool wrote = false;
    for (int eye = 0; eye < 2; ++eye) {
        if (!(eyes >> eye & 1) || s.aaRan[eye]) continue;
        const void* in[3];
        std::string why;
        if (!aa_pick(s.aaCopies, eye, src->pResource, static_cast<uint32_t>(od.Width), od.Height, in, why)) {
            aa_not_run(eye, why.c_str());
            continue;
        }
        if (w != g.eyeW && w != 2 * g.eyeW) {
            aa_not_run(eye, "the game's output isn't at its render size (an upscaling mode: not yet)");
            continue;
        }
        ID3D12Resource* const inputs[3] = {static_cast<ID3D12Resource*>(const_cast<void*>(in[0])),
                                           static_cast<ID3D12Resource*>(const_cast<void*>(in[1])),
                                           static_cast<ID3D12Resource*>(const_cast<void*>(in[2]))};
        // (a room texture: handed back into its slice 1 now, in the state the game's copy into it just left)
        wrote =
            aa_run(l, s, eye, inputs, dst->pResource, D3D12_RESOURCE_STATE_COPY_DEST, kAaSiteOutputCopy) == 1 || wrote;
    }
    s.aaCopies.clear();
    return wrote;
}

// A state this list's barriers left a subresource in (UINT_MAX: all of it): false when they never named it.
bool state_in_list(const ListState& s, ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out) {
    if (const auto it = s.states.find({r, sub}); it != s.states.end()) return out = it->second, true;
    if (const auto it = s.states.find({r, UINT_MAX}); it != s.states.end()) return out = it->second, true;
    return false;
}

// ---- instance doubling: command signatures, and the argument copy before a doubled ExecuteIndirect ----

using SignatureFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*,
                                                ID3D12RootSignature*, REFIID, void**);
SignatureFn signatureOriginal;
SRWLOCK signatureLock = SRWLOCK_INIT;
std::unordered_map<ID3D12CommandSignature*, IndirectLayout> signatures;  // by address (made again there: overwritten)

HRESULT STDMETHODCALLTYPE signatureHook(ID3D12Device* d, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                        ID3D12RootSignature* root, REFIID riid, void** out) {
    const HRESULT hr = signatureOriginal(d, desc, root, riid, out);
    if (FAILED(hr) || !desc || !out || !*out || ownCalls) return hr;
    const IndirectLayout l = indirect_layout(*desc);
    AcquireSRWLockExclusive(&signatureLock);
    signatures[static_cast<ID3D12CommandSignature*>(*out)] = l;
    ReleaseSRWLockExclusive(&signatureLock);
    if (say(kSaySignature, 16))
        logf("d3d12 multiview: command signature %p: %s (stride %u B, %u B of arguments, %u argument(s) before it)%s",
             *out,
             l.kind == 1   ? "DRAW"
             : l.kind == 2 ? "DRAW_INDEXED"
                           : "no draw argument",
             l.stride, l.commandBytes, l.before,
             l.kind == 1 || l.kind == 2 ? ": under a twin its commands run from our copy, InstanceCount doubled"
                                        : ": its ExecuteIndirects are left as the game makes them");
    return hr;
}

// Our argument ring (a buffer of ours in 256-byte blocks, freed by our fence as the heap tail's slots are) and the
// compute pass that copies a game's arguments into it with each InstanceCount doubled (kArgDoubleCs).
struct ArgRing {
    std::mutex setupLock;
    std::atomic<bool> ready{false};
    bool tried = false;       // (the pass: made once)
    uint64_t guardFrame = 0;  // (the buffer: the memory guard asked again 120 frames after a refusal)
    ComPtr<ID3D12Resource> buffer;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    std::shared_ptr<HeapRec> ring;  // (only its DescriptorRing: one slot a block)
};
ArgRing argRing;
constexpr uint32_t kArgBlock = 256;
constexpr uint32_t kArgBlocks = 262144;               // 64 MB: the stereo ExecuteIndirects of the frames in flight
constexpr uint32_t kArgMostBlocks = kArgBlocks / 16;  // one ExecuteIndirect's most (4 MB of arguments)

bool arg_ring_setup() {
    if (argRing.ready.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(argRing.setupLock);
    if (argRing.buffer) return true;
    if (!device) return false;
    Own own;
    auto fail = [](const char* why) {
        logf(
            "d3d12 multiview: doubling: our ExecuteIndirect argument copy not made (%s): stereo ExecuteIndirects stay "
            "as the game makes them (eyes only), doubling stays off while they're drawn",
            why);
        return false;
    };
    if (!argRing.pso) {
        if (argRing.tried) return false;
        argRing.tried = true;
        ComPtr<ID3DBlob> code, errors, blob;
        if (FAILED(D3DCompile(kArgDoubleCs, sizeof(kArgDoubleCs) - 1, "mv12_args", nullptr, nullptr, "main", "cs_5_0",
                              0, 0, &code, &errors)))
            return fail("its shader didn't compile");
        D3D12_ROOT_PARAMETER p[4] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[0].Descriptor = {0, 0};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[1].Descriptor = {1, 0};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[2].Descriptor = {0, 0};
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[3].Constants = {0, 0, 5};
        const D3D12_ROOT_SIGNATURE_DESC rd{4, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
            FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                IID_PPV_ARGS(&argRing.root))))
            return fail("its root signature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = argRing.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&argRing.pso)))) return fail("its pipeline");
    }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 uint64_t(kArgBlocks) * kArgBlock,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    // (the memory guard refusing: asked again 120 frames on, said by vram_room_for once)
    const uint64_t now = frames.load();
    if (argRing.guardFrame && now < argRing.guardFrame + 120) return false;
    if (!vram_room_for(device.Get(), bd.Width, kVramArgRing)) {
        argRing.guardFrame = now ? now : 1;
        return false;
    }
    if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&argRing.buffer))))
        return fail("its buffer");
    argRing.buffer->SetName(L"sim-qvfr multiview argument ring");
    argRing.ring = std::make_shared<HeapRec>();
    argRing.ring->ring.reset(kArgBlocks);
    logf(
        "d3d12 multiview: doubling: our ExecuteIndirect argument ring %u MB (%u-byte blocks, at most %u MB an "
        "ExecuteIndirect, freed as %s), its copy pass ready",
        uint32_t(bd.Width >> 20), kArgBlock, kArgMostBlocks * kArgBlock >> 20,
        opts.ringByFrames ? "frames pass" : "our fence on the game's queue passes them");
    argRing.ready.store(true, std::memory_order_release);
    return true;
}

const char* const kEiLeftWhy[kEiLefts] = {
    "its command signature was made out of our hooks' sight",
    "its command signature has no draw argument",
    "its arguments run past its buffer, or past our copy's limits (4 MB, 65535 groups)",
    "our argument ring is full (the GPU hasn't passed the frames that used it)",
    "our argument ring or its copy pass isn't there (logged)",
    "its argument or count buffer is in a write state (this list's barriers say so)",
};
void ei_left(const ListState& s, int why, bool counted) {
    eiLeft[why].fetch_add(1, std::memory_order_relaxed);
    if (say(kSayLeftAlone, 16))
        logf("d3d12 multiview: doubling: a stereo ExecuteIndirect left as the game made it (eyes only): %s",
             kEiLeftWhy[why]);
    not_doubled(s, kBlockEi, kEiLeftWhy[why], counted, kBlockCauses + why);
}

// A buffer's state for our copy pass: from this list's barriers (an upload heap's GENERIC_READ always), else COMMON
// (D3D12's implicit promotion and decay: a buffer this list never moved is read straight from COMMON, no barrier).
D3D12_RESOURCE_STATES arg_state(const ListState& s, ID3D12Resource* r) {
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    if (SUCCEEDED(r->GetHeapProperties(&hp, &hf)) && hp.Type == D3D12_HEAP_TYPE_UPLOAD)
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    for (const auto& [res, st] : s.argStates)
        if (res == r) return st;
    return D3D12_RESOURCE_STATE_COMMON;
}

// Whether an ExecuteIndirect can be doubled, and how (kEiLefts: yes): its signature's layout, the bytes and groups of
// the copy, the argument and count buffers' states read-only.
int arg_plan(const ListState& s, ID3D12CommandSignature* sig, UINT max, ID3D12Resource* args, UINT64 argOffset,
             ID3D12Resource* count, UINT64 countOffset, ArgPlan& plan) {
    if (!max || !args) return kEiNotDraw;  // (nothing drawn)
    bool known = false;
    AcquireSRWLockShared(&signatureLock);
    if (const auto it = signatures.find(sig); it != signatures.end()) plan.lay = it->second, known = true;
    ReleaseSRWLockShared(&signatureLock);
    if (!known) return kEiNoSignature;
    if (plan.lay.kind != 1 && plan.lay.kind != 2) return kEiNotDraw;
    const D3D12_RESOURCE_DESC d = real_desc(args);
    plan.bytes = indirect_bytes(plan.lay, max, d.Width > argOffset ? d.Width - argOffset : 0);
    plan.groups = (uint64_t(max) * (plan.lay.commandBytes / 4) + kArgDoubleGroup - 1) / kArgDoubleGroup;
    plan.blocks = (plan.bytes + kArgBlock - 1) / kArgBlock;
    if (!plan.bytes || plan.blocks > kArgMostBlocks || plan.groups > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
        return kEiTooBig;
    if (!read_only_state(arg_state(s, args)) || (count && !read_only_state(arg_state(s, count)))) return kEiState;
    plan.max = max;
    plan.args = args;
    plan.argOffset = argOffset;
    plan.count = count;
    plan.countOffset = countOffset;
    return kEiLefts;
}

// Before a doubled ExecuteIndirect: its arguments (the game's count of them when it gives a count buffer, at most
// MaxCommandCount, laid out as its signature says) copied into our ring by our compute pass, each InstanceCount doubled;
// StartInstanceLocation and every other argument as the game wrote them. A buffer in a read state of this list's
// barriers gets NON_PIXEL_SHADER_RESOURCE beside it for the pass and its state back after; one this list never moved
// is read from COMMON (no barrier). The game's compute pipeline and arguments are bound again after. False: a blocker
// (the ring full, or none), drawn as the game made it.
bool arg_copy(List* l, ListState& s, const ArgPlan& plan, ID3D12Resource*& copy, UINT64& copyOffset) {
    if (!arg_ring_setup()) {
        ei_left(s, kEiNoRing, true);
        return false;
    }
    uint32_t at = 0;
    if (!ring_take(s, argRing.ring, static_cast<uint32_t>(plan.blocks), at)) {
        ei_left(s, kEiRingFull, true);
        return false;
    }
    ID3D12Resource* ring = argRing.buffer.Get();
    Own own;  // (our calls: the hooks pass them through)
    D3D12_RESOURCE_BARRIER b[3] = {};
    UINT n = 0;
    ID3D12Resource* reads[2] = {plan.args, plan.count != plan.args ? plan.count : nullptr};
    D3D12_RESOURCE_STATES was[2] = {};
    bool moved[2] = {};
    for (int i = 0; i < 2; ++i) {
        if (!reads[i]) continue;
        was[i] = arg_state(s, reads[i]);
        moved[i] = was[i] != D3D12_RESOURCE_STATE_COMMON && !(was[i] & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (moved[i])
            b[n++].Transition = {reads[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, was[i],
                                 was[i] | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    }
    if (s.argRingState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        b[n++].Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, s.argRingState,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    if (n) l->ResourceBarrier(n, b);
    const UINT barriersBefore = n;
    l->SetPipelineState(argRing.pso.Get());
    l->SetComputeRootSignature(argRing.root.Get());
    l->SetComputeRootShaderResourceView(0, plan.args->GetGPUVirtualAddress() + plan.argOffset);
    l->SetComputeRootShaderResourceView(
        1, plan.count ? plan.count->GetGPUVirtualAddress() + plan.countOffset : plan.args->GetGPUVirtualAddress());
    l->SetComputeRootUnorderedAccessView(2, ring->GetGPUVirtualAddress() + uint64_t(at) * kArgBlock);
    const UINT k[5] = {plan.max, plan.lay.stride, plan.lay.commandBytes / 4, plan.lay.instanceOffset / 4,
                       plan.count ? 1u : 0u};
    l->SetComputeRoot32BitConstants(3, 5, k, 0);
    l->Dispatch(static_cast<UINT>(plan.groups), 1, 1);
    argDispatches.fetch_add(1, std::memory_order_relaxed);
    n = 0;
    for (int i = 0; i < 2; ++i)
        if (moved[i])
            b[n++].Transition = {reads[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 was[i] | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, was[i]};
    b[n++].Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
    l->ResourceBarrier(n, b);
    argBarriers.fetch_add(barriersBefore + n, std::memory_order_relaxed);
    s.argRingState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    restore_compute(l, s);
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
    copy = ring;
    copyOffset = uint64_t(at) * kArgBlock;
    argBytes.fetch_add(plan.bytes, std::memory_order_relaxed);
    if (say(kSayArgCopy, 2))
        logf(
            "d3d12 multiview: first stereo ExecuteIndirect doubled: at most %u command(s) of %u B (stride %u, "
            "InstanceCount at +%u, %s) copied from %p+%llu (state 0x%x%s) into our ring, InstanceCount x2",
            plan.max, plan.lay.commandBytes, plan.lay.stride, plan.lay.instanceOffset,
            plan.count ? "the game's count read on the GPU" : "no count buffer", static_cast<void*>(plan.args),
            static_cast<unsigned long long>(plan.argOffset), static_cast<unsigned>(was[0]),
            moved[0] ? ", made readable and put back" : ", read as it is");
    return true;
}
// Our ring back in COMMON as a list closes (the next list, maybe in the same submission, starts from COMMON).
void arg_ring_close(List* l, ListState& s) {
    if (s.argRingState == D3D12_RESOURCE_STATE_COMMON || !argRing.buffer) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {argRing.buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, s.argRingState,
                    D3D12_RESOURCE_STATE_COMMON};
    barrierOriginal(l, 1, &b);
    s.argRingState = D3D12_RESOURCE_STATE_COMMON;
}

// The batched copy (Options::eiBatch): its table ring (an upload buffer of ours, mapped, in 256-byte blocks freed as
// the argument ring's are), its pass (kArgBatchCs) and the command signature of its indirect dispatch.
struct ArgBatchPass {
    std::mutex setupLock;
    std::atomic<bool> ready{false};
    bool tried = false;
    ComPtr<ID3D12Resource> table;
    uint8_t* mapped = nullptr;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12CommandSignature> dispatch;
    std::shared_ptr<HeapRec> ring;
};
ArgBatchPass argBatch;
constexpr uint32_t kTableBlock = 256;
constexpr uint32_t kTableBlocks = 16384;  // 4 MB: ~500 runs' tables in flight
constexpr uint32_t kBatchBlocks = (kArgBatchBytes + kTableBlock - 1) / kTableBlock;

bool arg_batch_setup() {
    if (argBatch.ready.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(argBatch.setupLock);
    if (argBatch.ready.load(std::memory_order_acquire)) return true;
    if (argBatch.tried || !device) return false;
    argBatch.tried = true;
    Own own;
    auto fail = [](const char* why) {
        logf(
            "d3d12 multiview: doubling: our batched ExecuteIndirect argument copy not made (%s): one copy before each "
            "ExecuteIndirect (as ace_multiview_ei_batch=0)",
            why);
        return false;
    };
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kArgBatchCs, sizeof(kArgBatchCs) - 1, "mv12_arg_batch", nullptr, nullptr, "main", "cs_5_0", 0,
                          0, &code, &errors)))
        return fail("its shader didn't compile");
    D3D12_ROOT_PARAMETER p[4] = {};
    for (UINT i = 0; i < 3; ++i) {
        p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[i].Descriptor = {i, 0};
    }
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[3].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{4, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                            IID_PPV_ARGS(&argBatch.root))))
        return fail("its root signature");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = argBatch.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&argBatch.pso)))) return fail("its pipeline");
    D3D12_INDIRECT_ARGUMENT_DESC a{};
    a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_COMMAND_SIGNATURE_DESC sd{kArgBatchHeader, 1, &a, 0};
    if (FAILED(device->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&argBatch.dispatch))))
        return fail("its dispatch's command signature");
    const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 uint64_t(kTableBlocks) * kTableBlock,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    void* mapped = nullptr;
    const D3D12_RANGE none{0, 0};  // (never read back: written only)
    if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               nullptr, IID_PPV_ARGS(&argBatch.table))) ||
        FAILED(argBatch.table->Map(0, &none, &mapped)) || !mapped)
        return fail("its table buffer");
    argBatch.table->SetName(L"sim-qvfr multiview argument batch tables");
    argBatch.mapped = static_cast<uint8_t*>(mapped);
    argBatch.ring = std::make_shared<HeapRec>();
    argBatch.ring->ring.reset(kTableBlocks);
    logf(
        "d3d12 multiview: doubling: ExecuteIndirect argument copies batched (ace_multiview_ei_batch=1): one "
        "dispatch of ours copies a run of doubled ExecuteIndirects reading the same argument and count buffers (at "
        "most %u a run; "
        "a run ends at a game barrier that may make written arguments readable, a game copy or dispatch, an "
        "ExecuteIndirect not doubled, other buffers), tables in %u MB of upload memory",
        kArgBatchMost, uint32_t(bd.Width >> 20));
    argBatch.ready.store(true, std::memory_order_release);
    return true;
}

// Before a doubled ExecuteIndirect, batched: it joins the list's open run when it reads the same buffers and the run's
// table has room (its arguments copied by the run's dispatch, recorded before the run's first ExecuteIndirect: no
// write to them since, ei_cut); else a run opens here: the buffers made readable as arg_copy makes them, our ring in
// UAV, our dispatch (its groups and entries read from the table when it runs), all put back. 1: copied (the caller
// draws from `copy`); 0: a blocker (ei_left); -1: not for a batch (the caller copies it alone).
int arg_batch(List* l, ListState& s, const ArgPlan& plan, ID3D12Resource*& copy, UINT64& copyOffset) {
    if (!arg_ring_setup()) {
        ei_left(s, kEiNoRing, true);
        return 0;
    }
    if (!arg_batch_setup()) return -1;
    if (plan.argOffset + plan.bytes > UINT32_MAX || (plan.count && plan.countOffset > UINT32_MAX - 4))
        return -1;  // (the table's offsets are 32-bit)
    ListState::EiBatch& run = s.eiBatch;
    if (run.open && (plan.args != run.args || (plan.count && plan.count != run.count))) ei_cut(s, kEiCutBuffers);
    if (run.open && (run.entries >= kArgBatchMost || run.threads + plan.max > kArgBatchThreads)) ei_cut(s, kEiCutFull);
    if (!run.open) {
        uint32_t t = 0;
        if (!ring_take(s, argBatch.ring, kBatchBlocks, t)) return -1;  // (the tables in flight: copied alone)
        const uint64_t timed = prof_begin(l, s);
        ID3D12Resource* ring = argRing.buffer.Get();
        Own own;  // (our calls: the hooks pass them through)
        D3D12_RESOURCE_BARRIER b[3] = {};
        UINT n = 0;
        ID3D12Resource* reads[2] = {plan.args, plan.count != plan.args ? plan.count : nullptr};
        D3D12_RESOURCE_STATES was[2] = {};
        bool moved[2] = {};
        for (int i = 0; i < 2; ++i) {
            if (!reads[i]) continue;
            was[i] = arg_state(s, reads[i]);
            moved[i] =
                was[i] != D3D12_RESOURCE_STATE_COMMON && !(was[i] & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (moved[i])
                b[n++].Transition = {reads[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, was[i],
                                     was[i] | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        }
        if (s.argRingState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            b[n++].Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, s.argRingState,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        if (n) l->ResourceBarrier(n, b);
        const UINT barriersBefore = n;
        const UINT64 tableOffset = uint64_t(t) * kTableBlock;
        run = {true, plan.args, plan.count, argBatch.mapped + tableOffset, 0, 0};
        const uint32_t head[4] = {0, 1, 1, 0};  // (no entry yet: grown as the run's ExecuteIndirects come)
        std::memcpy(run.table, head, sizeof(head));
        l->SetPipelineState(argBatch.pso.Get());
        l->SetComputeRootSignature(argBatch.root.Get());
        l->SetComputeRootShaderResourceView(0, plan.args->GetGPUVirtualAddress());
        l->SetComputeRootShaderResourceView(1, (plan.count ? plan.count : plan.args)->GetGPUVirtualAddress());
        l->SetComputeRootShaderResourceView(2, argBatch.table->GetGPUVirtualAddress() + tableOffset);
        l->SetComputeRootUnorderedAccessView(3, ring->GetGPUVirtualAddress());
        indirectOriginal(l, argBatch.dispatch.Get(), 1, argBatch.table.Get(), tableOffset, nullptr, 0);
        n = 0;
        for (int i = 0; i < 2; ++i)
            if (moved[i])
                b[n++].Transition = {reads[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     was[i] | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, was[i]};
        b[n++].Transition = {ring, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
        l->ResourceBarrier(n, b);
        argBarriers.fetch_add(barriersBefore + n, std::memory_order_relaxed);
        argDispatches.fetch_add(1, std::memory_order_relaxed);
        argBatches.fetch_add(1, std::memory_order_relaxed);
        s.argRingState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        restore_compute(l, s);
        s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
        prof::end(l, timed, prof::kArgCopy);
        if (say(kSayArgBatch, 2))
            logf(
                "d3d12 multiview: a run of batched ExecuteIndirects opened: arguments %p (state 0x%x%s), count %p; "
                "one dispatch of ours before it copies each one's commands into our ring, InstanceCount x2",
                static_cast<void*>(plan.args), static_cast<unsigned>(was[0]),
                moved[0] ? ", made readable and put back" : ", read as it is", static_cast<void*>(plan.count));
    }
    uint32_t at = 0;
    if (!ring_take(s, argRing.ring, static_cast<uint32_t>(plan.blocks), at)) {
        ei_left(s, kEiRingFull, true);
        return 0;
    }
    const ArgBatchEntry e{static_cast<uint32_t>(run.threads),
                          plan.max,
                          plan.lay.stride,
                          plan.lay.commandBytes / 4,
                          plan.lay.instanceOffset / 4,
                          static_cast<uint32_t>(plan.argOffset),
                          at * kArgBlock,
                          plan.count ? static_cast<uint32_t>(plan.countOffset) : 0xffffffffu};
    std::memcpy(run.table + kArgBatchHeader + run.entries * kArgBatchEntry, &e, sizeof(e));
    ++run.entries;
    run.threads += plan.max;
    const uint32_t head[4] = {ei_batch_groups(run.threads), 1, 1, run.entries};
    std::memcpy(run.table, head, sizeof(head));
    copy = argRing.buffer.Get();
    copyOffset = uint64_t(at) * kArgBlock;
    argBytes.fetch_add(plan.bytes, std::memory_order_relaxed);
    return 1;
}

// The veil resampled per focus box into our texture of its size (each mip the game's view reads), on the game's list
// just before the doubled pass reads it. False with `why` (`transient`: a reason that passes, the focus image held).
bool resample_veil(List* l, ListState& s, const ViewRec& rec, const Geometry& g, const std::shared_ptr<HeapRec>& heap,
                   PostVeil*& out, const char*& why, int& transient) {
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return why = "a veil on a list that isn't a direct one", false;
    if (!post_setup()) return why = "our veil resample pipeline isn't there", false;
    if (!is_live(rec.resource)) return why = "a veil whose lifetime we don't follow", false;
    PostVeil* v = nullptr;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        const D3D12_RESOURCE_DESC src = real_desc(rec.resource);
        auto& slot = post.veils[rec.resource];
        if (slot && (slot->made.Width != src.Width || slot->made.Height != src.Height ||
                     slot->made.Format != src.Format || slot->made.MipLevels != src.MipLevels)) {
            logf(
                "d3d12 multiview: post: veil %p changed (%llux%u fmt %d, %u mips -> %llux%u fmt %d, %u mips): ours "
                "made "
                "again, the old one retired",
                static_cast<void*>(rec.resource), static_cast<unsigned long long>(slot->made.Width), slot->made.Height,
                static_cast<int>(slot->made.Format), slot->made.MipLevels, static_cast<unsigned long long>(src.Width),
                src.Height, static_cast<int>(src.Format), src.MipLevels);
            bury(std::move(slot->ours));
            slot.reset();
            bump(kVeilsRetired);
        }
        if (!slot) {
            auto made = std::make_unique<PostVeil>();
            made->source = rec.resource;
            made->made = src;
            made->viewFormat =
                rec.hasDesc && rec.srv.Format != DXGI_FORMAT_UNKNOWN ? rec.srv.Format : readable(src.Format);
            made->mips = src.MipLevels ? src.MipLevels : 1;
            if (is_typeless(made->viewFormat) || !uav_storable(made->viewFormat)) {
                post.veils.erase(rec.resource);
                return why = "a veil whose format takes no typed UAV store", false;
            }
            D3D12_RESOURCE_DESC d = src;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            d.Alignment = 0;
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            Own own;
            if (!vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramVeil)) {
                post.veils.erase(rec.resource);
                return why = "our veil texture left out (memory guard)", false;
            }
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, made->state, nullptr,
                                                       IID_PPV_ARGS(&made->ours)))) {
                post.veils.erase(rec.resource);
                transient = kTrVeilMade;
                return why = "our veil texture refused", false;
            }
            logf(
                "d3d12 multiview: post: veil %p %ux%u fmt %d (%u mip(s), 1/%u of the atlas): resampled per focus box "
                "into ours before each doubled pass that reads it",
                static_cast<void*>(rec.resource), rec.w, rec.h, static_cast<int>(made->viewFormat), made->mips,
                1u << veil_level(rec.w, rec.h, 2 * g.eyeW, g.eyeH));
            bump(kVeilsMade);
            slot = std::move(made);
        }
        v = slot.get();
    }
    uint32_t m0 = 0, n = v->mips;
    if (rec.hasDesc && rec.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
        m0 = rec.srv.Texture2D.MostDetailedMip;
        n = rec.srv.Texture2D.MipLevels == UINT(-1) ? v->mips - std::min(m0, v->mips) : rec.srv.Texture2D.MipLevels;
    }
    n = std::min(n, v->mips > m0 ? v->mips - m0 : 0u);
    if (!n) return why = "a veil view of no mip", false;
    // The source's state in this list: readable by a compute shader, or made so for our dispatch and put back.
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    for (uint32_t m = m0; m < m0 + n; ++m) {
        D3D12_RESOURCE_STATES st{};
        if (!state_in_list(s, rec.resource, m, st)) {
            transient = kTrVeilState;
            return why = "a veil whose state isn't known in this list", false;
        }
        if (st & ~D3D12_RESOURCE_STATE_GENERIC_READ) return why = "a veil in a write state", false;
        if (st == D3D12_RESOURCE_STATE_COMMON) return why = "a veil in the common state", false;
        if (st & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) continue;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {rec.resource, m, st, st | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    }
    uint32_t at = 0;
    if (!ring_take(s, heap, 2 * n, at)) {
        bump(kPostRingFull);
        transient = kTrRing;
        return why = "our heap tail is full (slots still in flight)", false;
    }
    const SIZE_T cpu0 = heap->cpu + static_cast<SIZE_T>(heap->count + at) * heap->step;
    const UINT64 gpu0 = heap->gpu + static_cast<UINT64>(heap->count + at) * heap->step;
    float rows[kRows * 4];
    remap_rows(g, true, rows);
    std::vector<D3D12_SHADER_RESOURCE_VIEW_DESC> svs(n);
    std::vector<D3D12_UNORDERED_ACCESS_VIEW_DESC> uvs(n);
    for (uint32_t i = 0; i < n; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC& sv = svs[i];
        sv.Format = v->viewFormat;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D = {m0 + i, 1, 0, 0.0f};
        D3D12_UNORDERED_ACCESS_VIEW_DESC& uv = uvs[i];
        uv.Format = v->viewFormat;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uv.Texture2D.MipSlice = m0 + i;
        if (!safe_srv(kSiteVeil, rec.resource, &sv) || !safe_uav(kSiteVeil, v->ours.Get(), &uv))
            return why = "safe validation refused a veil view", false;
    }
    D3D12_RESOURCE_BARRIER mine{};
    mine.Transition = {v->ours.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, v->state,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    to.push_back(mine);
    if (!safe_barriers(kSiteVeil, to.data(), to.size())) return why = "safe validation refused a veil barrier", false;
    Own own;
    for (uint32_t i = 0; i < n; ++i) {
        srvOriginal(device.Get(), rec.resource, &svs[i], {cpu0 + static_cast<SIZE_T>(2 * i) * heap->step});
        uavOriginal(device.Get(), v->ours.Get(), nullptr, &uvs[i],
                    {cpu0 + static_cast<SIZE_T>(2 * i + 1) * heap->step});
    }
    barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    psoOriginal(l, post.pso.Get());
    computeRootSigOriginal(l, post.root.Get());
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t w = std::max(1u, rec.w >> (m0 + i)), h = std::max(1u, rec.h >> (m0 + i));
        const float* e0 = rows + 8;
        const float* e1 = rows + 16;
        const float c[20] = {static_cast<float>(2 * g.eyeW),
                             static_cast<float>(g.eyeH),
                             static_cast<float>(g.focusW),
                             static_cast<float>(g.focusH),
                             e0[0],
                             e0[2],
                             e0[3],
                             0,
                             e1[0],
                             e1[2],
                             e1[3],
                             0,
                             e0[4],
                             e0[5],
                             e1[4],
                             e1[5],
                             static_cast<float>(w),
                             static_cast<float>(h),
                             0,
                             0};
        computeTableOriginal(l, 0, {gpu0 + static_cast<UINT64>(2 * i) * heap->step});
        computeConstsOriginal(l, 1, 20, c, 0);
        dispatchOriginal(l, (w + 7) / 8, (h + 7) / 8, 1);
    }
    std::swap(mine.Transition.StateBefore, mine.Transition.StateAfter);
    back.push_back(mine);
    barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    restore_compute(l, s);
    bump(kVeilsResampled);
    out = v;
    return true;
}

void note_post(ID3D12PipelineState* pso, bool dispatch, const char* why, const PassTally& t, const UINT (&groups)[3]) {
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(pso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    // (by its shaders, so a pipeline the game makes again is one line; the pointer only when no hash is known; the
    // groups too: one pipeline's dispatches over different grids are different passes)
    const uint64_t who = h.first || h.second ? h.first * 31 + h.second : reinterpret_cast<uint64_t>(pso);
    const uint64_t key = (who * 1099511628211ull ^ reinterpret_cast<uint64_t>(why)) * 1099511628211ull ^
                         (dispatch ? (uint64_t(groups[0]) << 32 | uint64_t(groups[1]) << 16 | groups[2]) : 0);
    AcquireSRWLockExclusive(&post.sayLock);
    const bool first = post.said.size() < 1024 && post.said.insert(key).second;
    ReleaseSRWLockExclusive(&post.sayLock);
    if (!first) return;
    char other[200] = "";
    if (t.otherUav)
        std::snprintf(other, sizeof(other), "; other UAV %p %llux%u%s", t.otherUavRes,
                      static_cast<unsigned long long>(t.otherUavW), t.otherUavH,
                      t.dummyUav == t.otherUav ? " (all null or 1x1: dummies)" : "");
    // (a dispatch's numthreads and the room UAVs' mips: a mip chain's levels told from a per-eye dispatch)
    uint32_t n[3] = {};
    if (dispatch && threads_of(pso, n)) {
        const size_t at = std::strlen(other);
        std::snprintf(other + at, sizeof(other) - at, "; numthreads %ux%ux%u", n[0], n[1], n[2]);
    }
    if (dispatch && t.roomUav) {
        const size_t at = std::strlen(other);
        std::snprintf(other + at, sizeof(other) - at, "; room UAV mips %u-%u", t.uavMipLo, t.uavMipHi);
    }
    logf(
        "d3d12 multiview: post: pipeline %p %016llx %016llx %s%s: %s (tables: room SRV %u, room UAV %u, veils %u, "
        "hand-backs %u, other SRV %u (atlas-size %u), other UAV %u, not recorded %u, unbounded %u (UAV %u); root UAV "
        "%s; heap indexed %s; targets: room %s, room depth %s, other %s%s)",
        static_cast<void*>(pso), static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second),
        dispatch ? "dispatch " : "full-screen draw",
        dispatch
            ? (std::to_string(groups[0]) + "x" + std::to_string(groups[1]) + "x" + std::to_string(groups[2])).c_str()
            : "",
        why, t.roomSrv, t.roomUav, t.veils, t.hands, t.otherSrv, t.atlasOther, t.otherUav, t.unrecorded, t.unbounded,
        t.unboundedUav, t.rootUav ? "yes" : "no", t.directHeap ? "yes" : "no", t.roomTarget ? "yes" : "no",
        t.roomDepth ? "yes" : "no", t.otherTarget ? "yes" : "no", other);
}

// Slice 1's SRV of a room texture: the game's view as slice 1's while its record is current and fits the live texture;
// else (a stale record: the address holds another texture now; or a view that doesn't fit) made from the live desc.
// Logged once per room texture and cause.
SRWLOCK refitLock = SRWLOCK_INIT;
std::unordered_set<uint64_t> refitSaid;
bool room_slice_view(const ViewRec& rec, D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
    const D3D12_RESOURCE_DESC d = real_desc(rec.resource);
    const bool current = view_record_current(rec.w, rec.h, rec.format, rec.mips, rec.samples, d);
    v = rec.srv;
    const bool sliced = rec.hasDesc && slice_srv(v);
    const char* fault = sliced ? srv_fault(&d, &v, is_typeless(d.Format)) : "not a 2D view";
    if (current && !fault) return true;
    const D3D12_SHADER_RESOURCE_VIEW_DESC game = rec.srv;
    const bool made = room_slice_srv_from_live(d, is_typeless(d.Format), rec.hasDesc ? &game : nullptr,
                                               rec.hasDesc && is_typeless(game.Format), v);
    const uint64_t key = reinterpret_cast<uint64_t>(rec.resource) * 2 + (current ? 1 : 0);
    AcquireSRWLockExclusive(&refitLock);
    const bool first = refitSaid.size() < 64 && refitSaid.insert(key).second;
    ReleaseSRWLockExclusive(&refitLock);
    if (first)
        logf(
            "d3d12 multiview: post: room %p's slice-1 view made from the live texture (%llux%u fmt %d, %u sample(s), "
            "%u mip(s)): %s (recorded: %llux%u fmt %d, %u sample(s), %u mip(s); view dimension %d fmt %d%s%s) -> "
            "dimension %d fmt %d%s",
            static_cast<void*>(rec.resource), static_cast<unsigned long long>(d.Width), d.Height,
            static_cast<int>(d.Format), d.SampleDesc.Count, mip_count(d),
            !current ? "a stale record (the address now holds another texture)" : "the game's view doesn't fit it",
            static_cast<unsigned long long>(rec.w), rec.h, static_cast<int>(rec.format), rec.samples, rec.mips,
            rec.hasDesc ? static_cast<int>(game.ViewDimension) : -1, rec.hasDesc ? static_cast<int>(game.Format) : -1,
            fault ? ": " : "", fault ? fault : "", static_cast<int>(v.ViewDimension), static_cast<int>(v.Format),
            made ? "" : " (none: no typed format; kept single)");
    return made;
}

// ---- focus screen masks (opts.screenMasks): a mask's producer drawn for the focus views, its reads pointed there ----
//
// A material's pixel shader reads a screen-space mask (shadows, ambient occlusion) at SV_Position / k through a bindless
// index in a constant buffer. Its focus twin then read the eye's mask at the eye position: the eye's resolution,
// magnified. Here, by structure only:
//  - the producer (dxil::producer_shape: a per-eye full-screen pass rebuilding positions from depth) is made again per
//    eye into its focus view by its per-eye twin (TEXCOORD the eye UV of each focus pixel; its eye-atlas reads mapped to
//    the focus view's own UV, their tables remade with slice-1 views), so the mask's slice 1 holds it at focus
//    resolution;
//  - the material twins' reads (dxil screenMasks) read, in a focus view whose slot is resolved, our table's slot for
//    that index: a slice-1 view of the texture the index names. Which texture: the index's value copied on the GPU at a
//    draw that reads it (never a Map of the game's memory), read back kMaskLag frames later, the heap slot it indexes
//    looked up in the views recorded. Resolved only when it names a room texture our producer twin wrote in the last
//    two frames, the same one two reads in a row; else that slot keeps the eye mask, the line says why.
constexpr uint32_t kMaskTableSlots = kFrames * dxil::kMaskSlots;  // a heap tail's last slots: a table per frame slot
constexpr uint32_t kMaskCopySlots = 64, kMaskCopyKeys = 8, kMaskCopyBytes = 256, kMaskStampAt = 64, kMaskLag = 3;

bool remake_descriptor(const ViewRec& rec, uint32_t id, HeapRec& heap, UINT index, SIZE_T dst, PostVeil* veil,
                       ID3D12Resource* hand, const char*& why, ID3D12Resource* scene, ID3D12Resource* sceneInput);

struct MaskKey {
    dxil::MaskRead read;
    ID3D12Resource* named = nullptr;  // the texture the last value read named (no reference; null: none)
    ViewRec rec{};                    // ... its view as the game made it
    uint32_t stable = 0;              // reads in a row that named it
    uint32_t value = 0;               // the index value last read back
    std::shared_ptr<HeapRec> heap;    // ... the heap and descriptor its value named (watched while resolved)
    UINT at = 0;
    uint64_t after = 0;  // reads of copies made up to this frame (+1) are stale (its descriptor written since)
    uint64_t copied = 0;              // the frame (+1) its value was last copied in
    uint64_t readOf = 0;              // the frame (+1) its last value read back is of
    uint32_t last = 0;                // ... and that value
    bool resolved = false;
    int said = -1;  // the last decision logged (MaskVerdict)
    // Each value read back lately (one register names a mask at some draws and another texture at others: the hi-Z),
    // at most kMaskValues: the slot resolves for the one whose texture our producer drew (mask_pick_value).
    struct Value {
        ID3D12Resource* named = nullptr;
        ViewRec rec{};
        uint32_t stable = 0;
        std::shared_ptr<HeapRec> heap;
        UINT at = 0;
        uint64_t readOf = 0;
    };
    std::map<uint32_t, Value> values;
    // ... this frame's copies: the buffers (root CBV addresses) copied from (each a draw whose value may differ)
    uint64_t copiedFrame = 0;
    D3D12_GPU_VIRTUAL_ADDRESS copiedFrom[4] = {};
    uint32_t copiedN = 0;
};
constexpr size_t kMaskValues = 8;
std::mutex maskLock;
std::map<int, MaskKey> maskKeys;                             // by table slot (maskLock)
// A room our producer twin wrote, held (a reference) until no table of ours can name it any more: a texture the game
// lets go stays alive while a recorded draw may read it (maskLock).
struct Produced {
    ComPtr<ID3D12Resource> ref;
    uint64_t frame = 0;  // the frame (+1) our producer last wrote its slice 1 (0: its last redraw refused)
    uint64_t held = 0;   // the last frame (+1) a table of ours was written naming it
    // A mask that isn't a room (drawn at its own scale of the atlas): our texture its focus views were drawn into (the
    // tables name it in its place), and the format our producer twin wrote it in.
    ComPtr<ID3D12Resource> ours;
    DXGI_FORMAT oursFormat = DXGI_FORMAT_UNKNOWN;
};
std::unordered_map<ID3D12Resource*, Produced> maskProduced;
// The tables as last written: each resolved slot's room (held) and view; a heap made later gets them in all its slots.
struct TableEntry {
    int slot = 0;
    ComPtr<ID3D12Resource> room;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
};
std::vector<TableEntry> maskTables;  // (maskLock)
std::atomic<uint64_t> maskBitsNow{0};
std::atomic<uint64_t> maskProducerDraws{0}, maskProducerRefused{0}, maskCopiesMade{0}, maskReadsDone{0},
    maskTableWrites{0}, maskTicks{0};

const char* mask_comp(int c) {
    static const char* const kNames[] = {"x", "y", "z", "w"};
    return c >= 0 && c < 4 ? kNames[c] : "?";
}

// A twin made with the rules: its indices known (by table slot), one line.
void masks_register(const Job& job, const MaskInfo& m) {
    std::string text;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        for (const dxil::MaskRead& r : m.reads) {
            // (a slot two indices name, the same register in two buffers or 16 registers apart: one key; each read's
            // own index is compared with the slot's value in the shader, so a read of another value keeps its mask)
            const auto [it, made] = maskKeys.try_emplace(r.slot);
            if (made) it->second.read = r;
            char one[160];
            std::snprintf(one, sizeof(one),
                          "%sthe index at cb space%u b%u register %d.%s -> slot %d (bindless t%u space%u)",
                          text.empty() ? "reads " : ", ", r.cbSpace, r.cbReg, r.reg, mask_comp(r.comp), r.slot,
                          r.srvLower, r.srvSpace);
            text += one;
        }
    }
    if (m.producer) {
        auto list = [](const std::vector<uint32_t>& b) {
            std::string t;
            for (size_t i = 0; i < b.size(); ++i)
                t += (i ? ", t" : "t") + std::to_string(b[i] & 0xffff) + " space" + std::to_string(b[i] >> 16);
            return t.empty() ? std::string("none") : t;
        };
        text += (text.empty() ? "" : "; ") + std::string("is a mask producer: its reads at eye-atlas UV mapped (") +
                list(m.mapped) + "), its other fixed reads left (" + list(m.unmapped) + ")";
    }
    if (m.producer ? say(kSayMaskProducerTwin, 32) : say(kSayMaskTwin, 64))
        logf("d3d12 multiview: screen masks: pipeline %p's %s twin %s", static_cast<void*>(job.game),
             job.perEye ? "per-eye" : "stereo", text.c_str());
}

std::shared_ptr<const MaskInfo> twin_masks(ID3D12PipelineState* game) {
    std::shared_ptr<const MaskInfo> m;
    AcquireSRWLockShared(&twinLock);
    if (const auto it = twins.find(game);
        it != twins.end() && it->second && it->second->pso.load(std::memory_order_acquire))
        m = it->second->masks;
    ReleaseSRWLockShared(&twinLock);
    return m;
}
std::shared_ptr<const MaskInfo> per_eye_masks(ID3D12PipelineState* game) {
    std::shared_ptr<const MaskInfo> m;
    AcquireSRWLockShared(&perEyeLock);
    if (const auto it = perEyes.find(game);
        it != perEyes.end() && it->second->twin && it->second->twin->pso.load(std::memory_order_acquire))
        m = it->second->twin->masks;
    ReleaseSRWLockShared(&perEyeLock);
    return m;
}

// The copy of the indices: a dispatch of ours reads them out of the game's buffer by its address (a root CBV).
constexpr char kMaskCopyCs[] = R"(
cbuffer G : register(b0) { uint4 rows[4096]; };
cbuffer I : register(b1) { uint4 code[2]; uint4 stamp; };
RWByteAddressBuffer o : register(u0);
[numthreads(16, 1, 1)] void main(uint i : SV_GroupThreadID) {
    if (i < 8) { const uint c = code[i >> 2][i & 3]; o.Store(i * 4, rows[c >> 2][c & 3]); }
    else if (i == 8) o.Store4(64, stamp);
}
)";
struct MaskCopy {
    uint64_t frame = 0;  // (+1) 0: free
    uint32_t n = 0;
    const void* pso = nullptr;  // (the game's pipeline of the draw it was copied at: the log names it)
    int slot[kMaskCopyKeys] = {};
    std::shared_ptr<HeapRec> heap[kMaskCopyKeys];
    UINT start[kMaskCopyKeys] = {};
};
struct MaskCap {
    std::mutex lock;  // all below
    ID3D12Device* device = nullptr;
    bool tried = false, ready = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> buffer, readback;
    const uint8_t* mapped = nullptr;
    MaskCopy copies[kMaskCopySlots];
    uint32_t next = 0;
} mcap;

void masks_reset_for(ID3D12Device* d) {
    std::lock_guard<std::mutex> lock(mcap.lock);
    if (mcap.device == d) return;
    if (mcap.readback && mcap.mapped) mcap.readback->Unmap(0, nullptr);
    if (mcap.buffer) bury(std::move(mcap.buffer));
    if (mcap.readback) bury(std::move(mcap.readback));
    mcap.mapped = nullptr;
    mcap.root.Reset();
    mcap.pso.Reset();
    mcap.tried = mcap.ready = false;
    mcap.device = d;
    for (MaskCopy& c : mcap.copies) c = MaskCopy{};
}

bool mask_setup() {  // (under mcap.lock)
    if (mcap.ready || mcap.tried) return mcap.ready;
    mcap.tried = true;
    if (!device) return false;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, 12};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           uint64_t(kMaskCopySlots) * kMaskCopyBytes,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    void* m = nullptr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    bool ok = SUCCEEDED(D3DCompile(kMaskCopyCs, sizeof(kMaskCopyCs) - 1, "mv12_masks", nullptr, nullptr, "main",
                                   "cs_5_0", 0, 0, &code, &errors)) &&
              SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
              SUCCEEDED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&mcap.root)));
    if (ok) {
        pd.pRootSignature = mcap.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ok = SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&mcap.pso))) &&
             SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&mcap.buffer)));
    }
    if (ok) {
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ok = SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&mcap.readback))) &&
             SUCCEEDED(mcap.readback->Map(0, nullptr, &m));
    }
    if (!ok) {
        log_line(
            "d3d12 multiview: screen masks: the indices' copy not made (shader, root signature or buffers): every "
            "slot keeps the eye mask");
        return false;
    }
    mcap.mapped = static_cast<const uint8_t*>(m);
    mcap.ready = true;
    return true;
}

// Before a draw of a twin that reads masks (once a frame each): the indices it reads copied out of the game's buffer.
// Never inside a render pass or on a list that isn't a direct one (a later draw this frame takes them).
void mask_capture(List* l, ListState& s, const MaskInfo& m) {
    if (m.reads.empty() || s.renderPass || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !s.gfxRoot) return;
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    if (s.maskCopyFrame != f) {
        s.maskCopyFrame = f;
        s.maskKnownN = 0;
    }
    if (s.maskShapeRoot != s.gfxRoot) {  // (looked up once per root signature bound)
        s.maskShapeRoot = s.gfxRoot;
        s.maskShape = shape_of(s.gfxRoot);
    }
    const std::shared_ptr<const RootShape> shape = s.maskShape;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape || !step) return;
    auto bufferOf = [&](const dxil::MaskRead& r) {  // (the root CBV the index is read from, at this draw)
        for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
            const TableShape& t = shape->params[i];
            if (t.rootCbv && t.cbvReg == r.cbReg && t.cbvSpace == r.cbSpace) return s.gfxCbv[i];
        }
        return D3D12_GPU_VIRTUAL_ADDRESS{0};
    };
    auto known = [&](int slot, D3D12_GPU_VIRTUAL_ADDRESS va) {
        for (uint32_t i = 0; i < s.maskKnownN; ++i)
            if (s.maskKnown[i].slot == slot && s.maskKnown[i].va == va) return true;
        return false;
    };
    bool all = true;  // (every (slot, buffer) it reads taken or tried in this list this frame: nothing to do)
    for (const dxil::MaskRead& r : m.reads) all = all && known(r.slot, bufferOf(r));
    if (all) return;
    const int64_t t0 = ticks();
    struct Want {
        int slot = 0;
        uint32_t code = 0;
        std::shared_ptr<HeapRec> heap;
        UINT start = 0;
    } want[kMaskCopyKeys];
    uint32_t n = 0;
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        for (const dxil::MaskRead& r : m.reads) {
            const auto it = maskKeys.find(r.slot);
            if (it == maskKeys.end() || n == kMaskCopyKeys) continue;
            MaskKey& key = it->second;
            if (key.copiedFrame != f) {
                key.copiedFrame = f;
                key.copiedN = 0;
            }
            if (key.copiedN == std::size(key.copiedFrom)) {  // (enough buffers this frame: the rest wait)
                if (s.maskKnownN < std::size(s.maskKnown)) s.maskKnown[s.maskKnownN++] = {r.slot, bufferOf(r)};
                continue;
            }
            D3D12_GPU_VIRTUAL_ADDRESS at = 0;
            int table = -1;
            UINT desc = 0;
            for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
                const TableShape& t = shape->params[i];
                if (t.rootCbv && t.cbvReg == r.cbReg && t.cbvSpace == r.cbSpace) at = s.gfxCbv[i];
                if (t.table && table < 0 && srv_descriptor(t, r.srvSpace, r.srvLower, desc))
                    table = static_cast<int>(i);
            }
            const char* why = !at ? "its constant buffer isn't a root CBV bound at the draw"
                              : table < 0 || !s.gfxTables[table] ? "its bindless table isn't bound at the draw"
                                                                 : nullptr;
            UINT base = 0;
            std::shared_ptr<HeapRec> heap;
            if (!why && !(heap = heap_at_gpu(s.gfxTables[table] + UINT64{desc} * step, base)))
                why = "its bindless table isn't in a heap we follow";
            auto note = [&] {
                if (!known(r.slot, at) && s.maskKnownN < std::size(s.maskKnown))
                    s.maskKnown[s.maskKnownN++] = {r.slot, at};
            };
            if (why) {
                if (say(kSayMaskCopy, 8))
                    logf(
                        "d3d12 multiview: screen masks: the index at register %d.%s (slot %d) not copied at a draw: %s",
                        r.reg, mask_comp(r.comp), r.slot, why);
                note();
                continue;
            }
            // (a buffer copied from this frame already, by any list: its value is known)
            if (std::find(key.copiedFrom, key.copiedFrom + key.copiedN, at) != key.copiedFrom + key.copiedN) {
                note();
                continue;
            }
            if (va && at != va) continue;  // (one buffer a copy: the next draw takes the rest)
            note();
            va = at;
            want[n++] = {r.slot, static_cast<uint32_t>(r.reg * 4 + r.comp), heap, base};
            key.copied = f;
            key.copiedFrom[key.copiedN++] = at;
        }
    }
    if (!n) return maskTicks.fetch_add(static_cast<uint64_t>(ticks() - t0)), void();
    uint32_t slot = 0;
    {
        std::lock_guard<std::mutex> lock(mcap.lock);
        if (!mask_setup()) return;
        slot = mcap.next++ % kMaskCopySlots;
        MaskCopy& c = mcap.copies[slot];
        c = MaskCopy{};
        c.frame = f;
        c.n = n;
        c.pso = s.gamePso;
        for (uint32_t i = 0; i < n; ++i) {
            c.slot[i] = want[i].slot;
            c.heap[i] = want[i].heap;
            c.start[i] = want[i].start;
        }
    }
    uint32_t k[12] = {};
    for (uint32_t i = 0; i < 8; ++i) k[i] = want[i < n ? i : 0].code;
    k[8] = static_cast<uint32_t>(f), k[9] = static_cast<uint32_t>(f >> 32), k[10] = 0x4b53414du;
    {
        Own own;
        l->SetPipelineState(mcap.pso.Get());
        l->SetComputeRootSignature(mcap.root.Get());
        l->SetComputeRootConstantBufferView(0, va);
        l->SetComputeRoot32BitConstants(1, 12, k, 0);
        l->SetComputeRootUnorderedAccessView(2, mcap.buffer->GetGPUVirtualAddress() + uint64_t(slot) * kMaskCopyBytes);
        l->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {mcap.buffer.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        l->ResourceBarrier(1, &b);
        l->CopyBufferRegion(mcap.readback.Get(), uint64_t(slot) * kMaskCopyBytes, mcap.buffer.Get(),
                            uint64_t(slot) * kMaskCopyBytes, kMaskCopyBytes);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        restore_compute(l, s);
    }
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
    maskCopiesMade.fetch_add(1, std::memory_order_relaxed);
    maskTicks.fetch_add(static_cast<uint64_t>(ticks() - t0));
}

// ---- focus screen masks: a compute mask producer's dispatches named (diagnostics for focus-resolution AO) ----
//
// At each dispatch of a recognised compute producer (mask_compute_check) in the first kAoFrames frames it runs, and
// again when its UAVs change (an AO setting: another texture or size), one line with what it binds, and one for each of
// the kAoFollow compute dispatches after it on its list (its blur isn't recognised). The producer's constant-buffer rows
// (its UV's, and 8, 12, 13 as far as it reads) and its bindless reads' indices are copied on the GPU by a dispatch of
// ours (never a Map of the game's memory: AMD's write-combined upload heaps) and named kMaskLag frames later. Its
// dispatches per frame: a line each second they change.
constexpr uint32_t kAoFollow = 4, kAoFrames = 8, kAoCopySlots = 32, kAoCopyBytes = 256, kAoStampAt = 128, kAoCodes = 32,
                   kAoIndices = 4, kAoCounts = 16;

std::mutex aoLinesLock;
std::deque<std::string> aoLines;  // the last lines (the tests read them)
void ao_log(const std::string& line) {
    log_line(line.c_str());
    std::lock_guard<std::mutex> lock(aoLinesLock);
    aoLines.push_back(line);
    if (aoLines.size() > 64) aoLines.pop_front();
}

const char* list_type_name(D3D12_COMMAND_LIST_TYPE t) {
    return t == D3D12_COMMAND_LIST_TYPE_DIRECT    ? "direct"
           : t == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute"
           : t == D3D12_COMMAND_LIST_TYPE_BUNDLE  ? "bundle"
                                                  : "other";
}

// A view as recorded: its resource, size, slices, mips and format, and whether it is a room (slice 1 exists; a depth
// room said against the one last bound as a depth target).
std::string ao_texture_text(const ViewRec& rec) {
    if (!rec.resource) return "a null view";
    Room room{};
    const bool isRoom = room_of(rec.resource, &room);
    uint32_t slices = 1;
    int viewDim = -1;
    if (rec.hasDesc && rec.kind == 1) {
        viewDim = static_cast<int>(rec.srv.ViewDimension);
        if (rec.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) slices = rec.srv.Texture2DArray.ArraySize;
    } else if (rec.hasDesc && rec.kind == 2) {
        viewDim = static_cast<int>(rec.uav.ViewDimension);
        if (rec.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) slices = rec.uav.Texture2DArray.ArraySize;
    }
    ID3D12Resource* const depth = lastDepthRoom.load(std::memory_order_relaxed);
    char t[320];
    std::snprintf(t, sizeof(t), "%p dim %d %ux%ux%u mips %u fmt %d view dim %d (%s", static_cast<void*>(rec.resource),
                  static_cast<int>(rec.dim), rec.w, rec.h, isRoom ? 2u : slices, static_cast<unsigned>(rec.mips),
                  static_cast<int>(rec.format), viewDim, isRoom ? "a room: slice 1 exists" : "not a room");
    std::string out = t;
    if (isRoom) {
        std::snprintf(t, sizeof(t), ", its slices %u mips, %s", room.mips,
                      rec.resource == depth ? "the depth room last bound as a depth target"
                                            : "not the depth room last bound as a depth target");
        out += t;
    }
    return out + ")";
}

// What a dispatch binds through its root signature: root descriptors (their addresses), root constants, and each table's
// descriptors as recorded (a bindless range named by where it starts). uavSig: its UAVs (resource and size), each
// dispatch's (text false: the signature only).
struct AoBinds {
    std::string text;
    uint64_t uavSig = 14695981039346656037ull;
};
AoBinds ao_binds(const ListState& s, const AoPipe* pipe, bool text) {
    AoBinds out;
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape) {
        if (text) out.text = "its root signature's shape isn't known";
        return out;
    }
    auto add = [&](const char* t) {
        if (!out.text.empty()) out.text += "; ";
        out.text += t;
    };
    auto sig = [&](uint64_t v) { out.uavSig = (out.uavSig ^ v) * 1099511628211ull; };
    char b[512];
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& t = shape->params[i];
        if (t.type == D3D12_ROOT_PARAMETER_TYPE_CBV || t.type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
            t.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            const D3D12_GPU_VIRTUAL_ADDRESS va = s.computeKind[i] >= 3 ? s.computeVa[i] : 0;
            if (t.type == D3D12_ROOT_PARAMETER_TYPE_UAV) sig(va);
            if (!text) continue;
            const bool cbv = t.type == D3D12_ROOT_PARAMETER_TYPE_CBV;
            std::snprintf(b, sizeof(b), "root %s %c%u space%u va 0x%llx",
                          cbv                                       ? "CBV"
                          : t.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "SRV"
                                                                    : "UAV",
                          cbv                                       ? 'b'
                          : t.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? 't'
                                                                    : 'u',
                          cbv ? t.cbvReg : t.reg, cbv ? t.cbvSpace : t.space, static_cast<unsigned long long>(va));
            add(b);
            continue;
        }
        if (t.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            if (!text) continue;
            std::string v;
            for (uint32_t k = 0; k < t.constants && k < 16; ++k) {
                char one[16];
                if (s.consts && (s.constSet[i] >> k & 1))
                    std::snprintf(one, sizeof(one), " 0x%x", s.consts[i * 64 + k]);
                else
                    std::snprintf(one, sizeof(one), " -");
                v += one;
            }
            std::snprintf(b, sizeof(b), "root constants b%u space%u:%s", t.reg, t.space, v.c_str());
            add(b);
            continue;
        }
        if (!t.table || t.sampler) continue;
        if (!s.computeTables[i]) {
            if (text) {
                std::snprintf(b, sizeof(b), "table (parameter %zu) not set", i);
                add(b);
            }
            continue;
        }
        UINT base = 0;
        const std::shared_ptr<HeapRec> heap = text ? heap_at_gpu(s.computeTables[i], base) : nullptr;
        auto ranges = [&](const std::vector<TableShape::SrvRange>& rs, bool uav) {
            for (const TableShape::SrvRange& r : rs) {
                if (r.count == UINT_MAX || r.count > 16) {  // (bindless: named where it starts, its reads by index)
                    if (!text) continue;
                    std::snprintf(b, sizeof(b),
                                  "%c%u.. space%u: a bindless range of %s descriptors from heap index %u%s",
                                  uav ? 'u' : 't', r.base, r.space,
                                  r.count == UINT_MAX ? "unbounded" : std::to_string(r.count).c_str(),
                                  heap ? base + r.offset : 0u, heap ? "" : " (in a heap we don't follow)");
                    add(b);
                    continue;
                }
                for (uint32_t k = 0; k < r.count; ++k) {
                    DescRecord d{};
                    const bool known = step && census_descriptor(s.computeTables[i] + UINT64{r.offset + k} * step, d);
                    if (uav) {
                        sig(known ? reinterpret_cast<uintptr_t>(d.resource) : 0);
                        sig(known ? uint64_t{d.w} << 32 | d.h : 0);
                    }
                    if (!text) continue;
                    bool sampled = false;
                    if (pipe && !uav)
                        for (const auto& u : pipe->shape.uvReads)
                            sampled = sampled || (!u.bindless && u.space == r.space && u.reg == r.base + k);
                    const bool stored =
                        pipe && uav && pipe->shape.uavSpace == r.space && pipe->shape.uavReg == r.base + k;
                    std::snprintf(b, sizeof(b), "%c%u space%u: %s%s", uav ? 'u' : 't', r.base + k, r.space,
                                  known ? ao_texture_text(d).c_str() : "not recorded",
                                  sampled  ? " [sampled at the thread's UV]"
                                  : stored ? " [stored at the thread's pixel]"
                                           : "");
                    add(b);
                }
            }
        };
        ranges(t.uavRanges, true);
        ranges(t.srvRanges, false);
    }
    if (text && shape->directHeap) add("the heap indexed directly (SM 6.6): its reads aren't in the tables");
    if (text && out.text.empty()) out.text = "nothing bound";
    return out;
}

// The copy of a producer's constant-buffer values: a dispatch of ours reads them out of the game's buffer by its root
// CBV address (each queue type its own buffers: never one resource's state in two queues at once).
constexpr char kAoCopyCs[] = R"(
cbuffer G : register(b0) { uint4 rows[4096]; };
cbuffer I : register(b1) { uint4 code[8]; uint4 stamp; };
RWByteAddressBuffer o : register(u0);
[numthreads(64, 1, 1)] void main(uint i : SV_GroupThreadID) {
    if (i < 32) { const uint c = code[i >> 2][i & 3]; o.Store(i * 4, rows[c >> 2][c & 3]); }
    else if (i == 32) o.Store4(128, stamp);
}
)";
struct AoCopy {
    uint64_t frame = 0;  // (+1) 0: free
    const void* pso = nullptr;
    uint64_t hash = 0;
    uint32_t dispatch = 0;
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    uint32_t cbSpace = 0, cbReg = 0;
    uint32_t rows = 0, n = 0;  // codes [0, rows x 4) are whole registers, the rest bindless indices
    uint32_t code[kAoCodes] = {};
    struct Index {
        uint32_t at = 0, space = 0, reg = 0;
        int row = 0, comp = 0;
        std::shared_ptr<HeapRec> heap;  // the heap and index of the range's first descriptor (null: not resolved)
        UINT base = 0;
    } index[kAoIndices];
    uint32_t indexN = 0;
};
struct AoCap {
    ID3D12Device* device = nullptr;
    bool tried = false, ready = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> buffer, readback;
    const uint8_t* mapped = nullptr;
    AoCopy copies[kAoCopySlots];
    uint32_t next = 0;
};
std::mutex aoCapLock;  // the two below
AoCap aoCaps[2];       // a direct list's, a compute list's

bool ao_setup(AoCap& c) {  // (under aoCapLock)
    if (c.device != device.Get()) {
        if (c.readback && c.mapped) c.readback->Unmap(0, nullptr);
        if (c.buffer) bury(std::move(c.buffer));
        if (c.readback) bury(std::move(c.readback));
        c.mapped = nullptr;
        c.root.Reset();
        c.pso.Reset();
        c.tried = c.ready = false;
        c.device = device.Get();
        for (AoCopy& k : c.copies) k = AoCopy{};
    }
    if (c.ready || c.tried) return c.ready;
    c.tried = true;
    if (!device) return false;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, kAoCodes + 4};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           uint64_t(kAoCopySlots) * kAoCopyBytes,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    void* m = nullptr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    bool ok = SUCCEEDED(D3DCompile(kAoCopyCs, sizeof(kAoCopyCs) - 1, "mv12_ao", nullptr, nullptr, "main", "cs_5_0", 0,
                                   0, &code, &errors)) &&
              SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
              SUCCEEDED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&c.root)));
    if (ok) {
        pd.pRootSignature = c.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ok = SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&c.pso))) &&
             SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&c.buffer)));
    }
    if (ok) {
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ok = SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&c.readback))) &&
             SUCCEEDED(c.readback->Map(0, nullptr, &m));
    }
    if (!ok) {
        log_line(
            "d3d12 multiview: screen masks: ao cb values: the copy not made (shader, root signature or buffers): the "
            "producers' constants aren't named");
        return false;
    }
    c.mapped = static_cast<const uint8_t*>(m);
    c.ready = true;
    return true;
}

// After a producer's dispatch that is named: its rows and bindless indices copied (one buffer each copy, at most two).
// Null: copied; else why not.
const char* ao_copy(List* l, ListState& s, const AoPipe& pipe) {
    const D3D12_COMMAND_LIST_TYPE type = l->GetType();
    const int capAt = type == D3D12_COMMAND_LIST_TYPE_DIRECT ? 0 : type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? 1 : -1;
    if (capAt < 0) return "not a direct or compute list";
    if (s.renderPass) return "inside a render pass";
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape) return "its root signature's shape isn't known";
    auto rootCbv = [&](uint32_t space, uint32_t reg) {
        for (size_t i = 0; i < shape->params.size() && i < 64; ++i)
            if (shape->params[i].rootCbv && shape->params[i].cbvReg == reg && shape->params[i].cbvSpace == space &&
                s.computeKind[i] == 3)
                return s.computeVa[i];
        return D3D12_GPU_VIRTUAL_ADDRESS{0};
    };
    // (the rows its shader reads: its UV's, and 8, 12, 13 up to the last register it reads; never past its buffer)
    const dxil::ComputeProducerShape& c = pipe.shape;
    int last = c.block + 3;
    for (const int r : c.uvRows) last = std::max(last, r);
    std::vector<int> rows(c.uvRows.begin(), c.uvRows.end());
    for (const int r : {8, 12, 13})
        if (r <= last && std::find(rows.begin(), rows.end(), r) == rows.end()) rows.push_back(r);
    std::sort(rows.begin(), rows.end());
    if (rows.size() > 6) rows.resize(6);
    struct Want {
        uint32_t space, reg;
        AoCopy copy;
    };
    Want want[2];
    uint32_t wantN = 0;
    auto wantOf = [&](uint32_t space, uint32_t reg) -> AoCopy* {
        for (uint32_t i = 0; i < wantN; ++i)
            if (want[i].space == space && want[i].reg == reg) return &want[i].copy;
        if (wantN == 2) return nullptr;
        want[wantN] = {space, reg, AoCopy{}};
        return &want[wantN++].copy;
    };
    if (AoCopy* k = wantOf(c.cbSpace, c.cbReg)) {
        for (const int r : rows)
            for (uint32_t j = 0; j < 4; ++j) k->code[k->n++] = static_cast<uint32_t>(r) * 4 + j;
        k->rows = k->n / 4;
    }
    for (const auto& u : c.uvReads) {
        if (!u.bindless || u.cbRow < 0) continue;
        AoCopy* k = wantOf(u.cbSpace, u.cbReg);
        if (!k || k->n == kAoCodes || k->indexN == kAoIndices) continue;
        AoCopy::Index& x = k->index[k->indexN++];
        x.at = k->n;
        x.space = u.space;
        x.reg = u.reg;
        x.row = u.cbRow;
        x.comp = u.cbComp;
        k->code[k->n++] = static_cast<uint32_t>(u.cbRow) * 4 + static_cast<uint32_t>(u.cbComp);
        for (size_t i = 0; i < shape->params.size() && i < 64 && step; ++i) {  // (the range's first descriptor)
            uint32_t at = 0;
            if (shape->params[i].table && s.computeTables[i] && srv_descriptor(shape->params[i], u.space, u.reg, at)) {
                x.heap = heap_at_gpu(s.computeTables[i] + UINT64{at} * step, x.base);
                break;
            }
        }
    }
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    uint32_t made = 0;
    for (uint32_t w = 0; w < wantN; ++w) {
        AoCopy& k = want[w].copy;
        k.va = rootCbv(want[w].space, want[w].reg);
        if (!k.va || !k.n) continue;
        k.frame = f;
        k.pso = s.gamePso;
        k.hash = pipe.hash;
        k.dispatch = s.dispatchN;
        k.cbSpace = want[w].space;
        k.cbReg = want[w].reg;
        uint32_t slot = 0;
        ID3D12PipelineState* ourPso = nullptr;
        ID3D12RootSignature* ourRoot = nullptr;
        ID3D12Resource *buffer = nullptr, *readback = nullptr;
        {
            std::lock_guard<std::mutex> lock(aoCapLock);
            AoCap& cap = aoCaps[capAt];
            if (!ao_setup(cap)) return "the copy isn't made (see its line)";
            slot = cap.next++ % kAoCopySlots;
            cap.copies[slot] = k;
            ourPso = cap.pso.Get();
            ourRoot = cap.root.Get();
            buffer = cap.buffer.Get();
            readback = cap.readback.Get();
        }
        uint32_t consts[kAoCodes + 4] = {};
        for (uint32_t i = 0; i < kAoCodes; ++i) consts[i] = k.code[i < k.n ? i : 0];
        consts[kAoCodes] = static_cast<uint32_t>(f);
        consts[kAoCodes + 1] = static_cast<uint32_t>(f >> 32);
        consts[kAoCodes + 2] = 0x4f415153u;
        {
            Own own;
            l->SetPipelineState(ourPso);
            l->SetComputeRootSignature(ourRoot);
            l->SetComputeRootConstantBufferView(0, k.va);
            l->SetComputeRoot32BitConstants(1, kAoCodes + 4, consts, 0);
            l->SetComputeRootUnorderedAccessView(2, buffer->GetGPUVirtualAddress() + uint64_t(slot) * kAoCopyBytes);
            l->Dispatch(1, 1, 1);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {buffer, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            l->ResourceBarrier(1, &b);
            l->CopyBufferRegion(readback, uint64_t(slot) * kAoCopyBytes, buffer, uint64_t(slot) * kAoCopyBytes,
                                kAoCopyBytes);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            l->ResourceBarrier(1, &b);
            restore_compute(l, s);
        }
        s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
        ++made;
    }
    return made ? nullptr : "its constant buffer isn't a root CBV set at the dispatch";
}

// Each producer's dispatches per frame (by the frame they were recorded in), and its own log state.
struct AoCount {
    const void* pso = nullptr;
    uint64_t hash = 0, frame = 0;
    uint32_t cur = 0, least = 0, most = 0, framesSeen = 0;
    uint64_t logFrame = 0;  // the frame its dispatches are named in (one of its first kAoFrames)
    uint32_t framesLogged = 0;
    SeenOnce<uint64_t, 4> uavs;  // its UAV signatures named lately
};
std::mutex aoLock;
std::vector<AoCount> aoCounts;  // (aoLock) at most kAoCounts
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
        if (!say(kSayAoValues, 160)) break;
        const AoCopy& c = d.copy;
        char t[512];
        std::snprintf(t, sizeof(t),
                      "d3d12 multiview: screen masks: ao cb values: pipeline %p (cs %016llx) dispatch #%u, frame %llu, "
                      "cb space%u b%u va 0x%llx:",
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
int mask_bind(List* l, ListState& s, const MaskInfo& m, uint32_t slot) {
    if (m.reads.empty() || s.maskIndex == UINT32_MAX) return 0;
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
    if (s.maskTable != gpu) {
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
bool mask_producer_divert(ListState& s) {
    if (!opts.screenMasks || !(opts.stages & kStagePerEye) || s.vpN != 1 || !s.gamePso) return false;
    Geometry g;
    int eye = 0;
    if (!geometry_now(g) || !eye_of_viewport(g, s.vps[0], eye)) return false;
    ID3D12PipelineState* twin = nullptr;
    bool refused = false;
    int uav = -1;
    if (per_eye_twin(s.gamePso, twin, refused, uav) != 2) return false;
    const std::shared_ptr<const MaskInfo> m = per_eye_masks(s.gamePso);
    return m && m->producer;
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
            if (rec.kind != 1 || !rec.resource || !room_of(rec.resource)) continue;
            uint32_t binding = UINT32_MAX;
            for (const TableShape::SrvRange& r : ts.srvRanges)
                if (k >= r.offset && k - r.offset < r.count) binding = r.space << 16 | (r.base + k - r.offset);
            if (std::find(m.mapped.begin(), m.mapped.end(), binding) == m.mapped.end())
                return why =
                           "a mask producer reading a room texture at a coordinate other than the eye-atlas UV "
                           "(its slice 1 would be read at the eye's place): eye only",
                       false;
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
// The GPU profile's P6 (mv12_gpu_profile_mask_phase=1): a producer left to the eye as a refused one is (its readers
// suspended this frame and until it is drawn again), not counted as refused; said once a run.
void mask_phase_skip(ListState& s) {
    mask_refused(s, false);
    static std::atomic<bool> skipSaid{false};
    if (!skipSaid.exchange(true))
        logf(
            "d3d12 multiview: gpu profile: P6: mask producer %p not made again into its focus view (the phase without "
            "focus screen masks: its readers read the eye masks until it is drawn again)",
            static_cast<void*>(s.gamePso));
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
            p.held = std::max(p.held, f);
        }
    }
    maskProducerDraws.fetch_add(1, std::memory_order_relaxed);
}

// ---- a mask the game draws at its own scale of the atlas (not a room: a half-resolution one) ----
//
// Its producer draws one eye at a time into a texture of its own size (any scale of the atlas: eye_of_scaled_viewport).
// Our texture for it is the atlas's size with two slices, the focus views at their own pixels in slice 1 as in a room:
// the producer computes each texel from TEXCOORD and its point reads at the eye-atlas UV only (nothing of its
// target's size), so its per-eye twin draws the focus view there at full focus density, and the readers' rewritten
// reads (SV_Position / k: a UV over the atlas) read it at their own focus pixel, no coordinate changed. The tables
// name ours in place of the game's mask; every other draw keeps the game's.
struct MaskOurs {
    ComPtr<ID3D12Resource> tex;
    // (its own RTV heap, written once when the texture is made, never again: a list recording elsewhere may be
    // binding it; buried with it)
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_RESOURCE_DESC made{};
    DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;  // the RTV's format
    uint64_t bytes = 0;                      // (the memory guard's count of ours, taken back when buried)
};
std::mutex maskOursLock;
std::unordered_map<ID3D12Resource*, MaskOurs> maskOurs;  // by the game's mask texture (maskOursLock)
std::vector<std::pair<uint64_t, ComPtr<ID3D12DescriptorHeap>>> maskHeapGrave;  // (maskOursLock) released then
std::unordered_set<ID3D12Resource*> maskNamed;  // textures a read index named lately (maskLock): the masks in use
constexpr D3D12_RESOURCE_STATES kMaskOursRest =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

void mask_ours_bury(MaskOurs& m) {  // (maskOursLock)
    if (m.bytes) vram_unmade(kVramMask, m.bytes);
    m.bytes = 0;
    bury(std::move(m.tex));  // (lists recorded lately may still draw into it or read it)
    if (m.rtvHeap) maskHeapGrave.emplace_back(frames.load() + kGraveFrames, std::move(m.rtvHeap));
}

// Our texture for the game's mask `t`: the atlas's size, two slices (the per-eye twin writes slice 1), the game's
// format; made again with its own RTV heap when the atlas, the format or the view format changes (the old pair
// buried). The caller holds both while it records. False with why.
bool mask_ours_for(const Geometry& g, const PlainRtv& t, ComPtr<ID3D12Resource>& tex,
                   ComPtr<ID3D12DescriptorHeap>& heap, const char*& why) {
    if (!device) return why = "no device yet", false;
    const D3D12_RESOURCE_DESC gd = t.resource->GetDesc();
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                2ull * g.eyeW,
                                g.eyeH,
                                2,
                                1,
                                gd.Format,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    std::lock_guard<std::mutex> lock(maskOursLock);
    MaskOurs& m = maskOurs[t.resource];
    if (!m.tex || m.made.Width != d.Width || m.made.Height != d.Height || m.made.Format != d.Format ||
        m.view != t.format) {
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
        v.Texture2DArray = {0, 0, 2, 0};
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
                "atlas): our texture %p %llux%u fmt %d made for it, its focus views in slice 1 at full focus density",
                static_cast<void*>(t.resource), static_cast<unsigned long long>(t.w), t.h, static_cast<int>(gd.Format),
                t.w / (2.0 * g.eyeW), static_cast<double>(t.h) / g.eyeH, static_cast<void*>(made.Get()),
                static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format));
    }
    tex = m.tex;
    heap = m.rtvHeap;
    return true;
}

// A plain target's producer refused (logged once a pipeline and reason).
void mask_plain_said(ListState& s, const char* why) {
    static SeenOnce<uint64_t, 64> plainSaid;
    const uint64_t key = reinterpret_cast<uint64_t>(s.gamePso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(why);
    if (plainSaid.first(key) && say(kSayMaskPlain, 32))
        logf(
            "d3d12 multiview: screen masks: pipeline %p, a mask producer drawing the game's mask %p %llux%u (not a "
            "room), not made again into its focus view: %s",
            static_cast<void*>(s.gamePso), static_cast<void*>(s.maskRt.resource),
            static_cast<unsigned long long>(s.maskRt.w), s.maskRt.h, why);
}

// post_after: a full-screen draw over one eye of a target that isn't a room but holds both eyes at some scale of the
// atlas, once a read index has named that target (a mask in use: nothing is queued or drawn for any other pass). A
// mask producer's per-eye twin (queued at first sight) then draws that eye's focus view into our texture for the
// mask, with the producer's room reads remade from slice 1; the game's target, pipeline, tables, viewports, scissors
// and constants put back. False: not one (or refused: the log says why), the game's draw alone.
template <typename Again>
bool mask_plain_producer(List* l, ListState& s, Again again) {
    if (passing || ownCalls || !opts.screenMasks || !(opts.stages & kStagePerEye) || s.vpN != 1 || !s.gamePso ||
        prof::phase_eyes_only(s.profPhase) || !s.maskRt.resource || s.rootIndex == UINT32_MAX || !is_active() ||
        !opts.secondDraw)
        return false;
    Geometry g;
    int eye = 0;
    double scale[2];
    if (!geometry_now(g) || !eye_of_scaled_viewport(g, s.vps[0], s.maskRt.w, s.maskRt.h, eye, scale)) return false;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        if (!maskNamed.count(s.maskRt.resource)) return false;  // (no reader has named it: not a mask in use)
    }
    ID3D12PipelineState* twin = nullptr;
    bool refused = false;
    int writesUav = -1;
    if (per_eye_twin(s.gamePso, twin, refused, writesUav) != 2) return false;  // (queued: from a later frame on)
    const std::shared_ptr<const MaskInfo> masks = per_eye_masks(s.gamePso);
    if (!masks || !masks->producer) return false;
    if (prof::phase_no_masks(s.profPhase)) return mask_phase_skip(s), false;  // (the GPU profile's P6)
    const bool scaled = std::fabs(scale[0] - 1.0) > 1e-6 || std::fabs(scale[1] - 1.0) > 1e-6;
    const char* why = s.maskRtDepth                                    ? "a depth target bound with it: eye only"
                      : s.renderPass                                   ? "inside a render pass: eye only"
                      : writesUav == 1                                 ? "its shaders declare a UAV: eye only"
                      : l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ? "not a direct list: eye only"
                      : scaled && masks->readsPos != 0
                          ? "it reads SV_Position, which its twin maps at the atlas's scale, and draws at another: eye "
                            "only"
                          : nullptr;
    if (!why && writesUav < 0) {  // (not known from its shaders: its root signature and what is bound)
        const std::shared_ptr<const RootShape> shape = s.gfxRoot ? shape_of(s.gfxRoot) : nullptr;
        if (!shape || draw_may_write_uav(*shape, s.gfxTables, s.gfxUavSet))
            why = shape ? "its root signature binds a UAV (or the heap) and its shaders don't say: eye only"
                        : "its root signature wasn't seen made: eye only";
    }
    ComPtr<ID3D12Resource> ours;
    ComPtr<ID3D12DescriptorHeap> oursHeap;  // (held while recorded: another thread may make them again)
    Passing p;
    MaskSwaps swaps;
    // (its reads first: a producer refused there never gets a texture of ours; false: `why` says)
    if (!why && mask_producer_begin(l, s, *masks, swaps, why) && !mask_ours_for(g, s.maskRt, ours, oursHeap, why))
        for (uint32_t j = 0; j < swaps.n; ++j) gfxTableOriginal(l, swaps.param[j], {s.gfxTables[swaps.param[j]]});
    if (why) {
        mask_refused(s);
        mask_plain_said(s, why);
        return false;
    }
    if (say(kSayMaskProducer, 4))
        logf(
            "d3d12 multiview: screen masks: pipeline %p, a mask producer drawing the game's mask %p %llux%u (%.3f x "
            "%.3f of the atlas, the %s eye's viewport), made again into the %s eye's focus view in our texture %p",
            static_cast<void*>(s.gamePso), static_cast<void*>(s.maskRt.resource),
            static_cast<unsigned long long>(s.maskRt.w), s.maskRt.h, scale[0], scale[1], eye ? "right" : "left",
            eye ? "right" : "left", static_cast<void*>(ours.Get()));
    const uint32_t slot = frameSlot.load(std::memory_order_acquire);
    const uint64_t timed = prof_begin(l, s);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {ours.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kMaskOursRest,
                    D3D12_RESOURCE_STATE_RENDER_TARGET};
    {
        Own own;
        l->ResourceBarrier(1, &b);
    }
    // (view 0, the eye's, culled: an empty scissor; the twin draws its focus view only, slice 0 of ours is never read)
    const D3D12_VIEWPORT v[2] = {s.vps[0], focus_viewport(g, eye, s.vps[0].MinDepth, s.vps[0].MaxDepth)};
    const D3D12_RECT r[2] = {{0, 0, 0, 0},
                             {static_cast<LONG>(v[1].TopLeftX), 0, static_cast<LONG>(v[1].TopLeftX + v[1].Width),
                              static_cast<LONG>(v[1].Height)}};
    const D3D12_CPU_DESCRIPTOR_HANDLE oursRtv = oursHeap->GetCPUDescriptorHandleForHeapStart();
    omOriginal(l, 1, &oursRtv, FALSE, nullptr);
    psoOriginal(l, twin);
    viewportsOriginal(l, 2, v);
    scissorsOriginal(l, 2, r);
    l->SetGraphicsRootConstantBufferView(s.rootIndex, per_eye_producer_cbv(slot, eye, swaps.unmapped));
    again();
    for (uint32_t j = 0; j < swaps.n; ++j) gfxTableOriginal(l, swaps.param[j], {s.gfxTables[swaps.param[j]]});
    l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv(false));
    s.cbvSlot = UINT32_MAX;
    psoOriginal(l, s.gamePso);
    viewportsOriginal(l, s.vpN, s.vps);
    if (s.scN) {
        scissorsOriginal(l, s.scN, s.scs);
    } else {  // (none set by the game: its viewport's rectangle, as D3D12's default-less state needs one)
        const D3D12_RECT eyeRect{static_cast<LONG>(v[0].TopLeftX), static_cast<LONG>(v[0].TopLeftY),
                                 static_cast<LONG>(v[0].TopLeftX + v[0].Width),
                                 static_cast<LONG>(v[0].TopLeftY + v[0].Height)};
        scissorsOriginal(l, 1, &eyeRect);
    }
    omOriginal(l, 1, &s.maskRtv, FALSE, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    {
        Own own;
        l->ResourceBarrier(1, &b);
    }
    prof::end(l, timed, prof::kMaskPlain);
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        Produced& pr = maskProduced[s.maskRt.resource];
        if (!pr.ref) pr.ref = s.maskRt.resource;  // (bound as a target on this list: alive; held from now on)
        pr.ours = ours;
        pr.oursFormat = s.maskRt.format;
        pr.frame = f;
        pr.held = std::max(pr.held, f);
    }
    maskProducerDraws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// A table's view of our texture for a mask that isn't a room: its slice 1, in the reader's view format (else the one
// our producer twin wrote it in), mip 0 only.
bool mask_ours_view(const ViewRec& rec, DXGI_FORMAT written, D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
    v = {};
    const bool game = rec.hasDesc && rec.srv.Format != DXGI_FORMAT_UNKNOWN;
    v.Format = game ? rec.srv.Format : written;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    v.Shader4ComponentMapping = game ? rec.srv.Shader4ComponentMapping : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2DArray = {0, 1, 1, 1, 0, 0.0f};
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
    kMaskResolvedOurs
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
uint64_t masks_frame(uint32_t next, uint32_t (&values)[32]) {
    std::memset(values, 0, sizeof(values));
    if (!opts.screenMasks) return 0;
    ao_frame();  // (the compute producers' diagnostics)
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
    };
    std::vector<Write> writes;
    {
        std::lock_guard<std::mutex> lock(maskLock);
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
            val.stable = named && named == val.named ? val.stable + 1 : 1;
            val.named = named;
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
            for (const auto& [value, val] : k.values)  // (the masks in use: a plain target's producer drawn for them)
                if (val.named) maskNamed.insert(val.named);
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
                writes.push_back({slot, ours ? p.ours : p.ref, k.rec, ours, p.oursFormat});
            } else {
                writes.push_back({slot, nullptr, {}});
            }
            const int verdict = v == kMaskResolved && ours ? kMaskResolvedOurs : v;
            // (each slot's verdict and texture once: two textures the index names in turn would flip it every frame)
            static SeenOnce<uint64_t, 256> verdictsSaid;
            const uint64_t verdictKey = (uint64_t(slot) << 56) ^ (uint64_t(verdict) << 48) ^
                                        (reinterpret_cast<uintptr_t>(k.named) & 0xffffffffffffull);
            const bool first = verdict != k.said && verdictsSaid.first(verdictKey);
            k.said = verdict;
            if (first) {
                char tex[48] = "";
                if (verdict == kMaskResolved || verdict == kMaskResolvedOurs || verdict == kMaskNotRoom ||
                    verdict == kMaskNotProduced)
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
    std::vector<TableEntry> table;
    for (Write& w : writes) {
        TableEntry t;
        t.slot = w.slot;
        if (w.room && (w.ours ? mask_ours_view(w.rec, w.oursFormat, t.view) : room_slice_view(w.rec, t.view)) &&
            safe_srv(kSiteRemake, w.room.Get(), &t.view))
            t.room = w.room;
        else if (w.room)
            bits &= ~(1ull << w.slot);  // (no view of its slice 1: the eye mask)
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
    static uint64_t last[6] = {};
    const ULONGLONG nowTick = GetTickCount64();
    if (nowTick - lastTick >= 1000) {
        const uint64_t c[6] = {maskProducerDraws.load(), maskProducerRefused.load(), maskCopiesMade.load(),
                               maskReadsDone.load(),     maskTableWrites.load(),     maskTicks.load()};
        size_t known = 0;
        {
            std::lock_guard<std::mutex> lock(maskLock);
            known = maskKeys.size();
        }
        logf(
            "d3d12 multiview: screen masks: per second: producer draws %llu (eye only %llu), index copies %llu, reads "
            "back %llu, table descriptors written %llu, our CPU %.3f ms; slots resolved %llu of %zu known",
            static_cast<unsigned long long>(c[0] - last[0]), static_cast<unsigned long long>(c[1] - last[1]),
            static_cast<unsigned long long>(c[2] - last[2]), static_cast<unsigned long long>(c[3] - last[3]),
            static_cast<unsigned long long>(c[4] - last[4]), ms(c[5] - last[5]),
            static_cast<unsigned long long>(__popcnt64(bits)), known);
        std::memcpy(last, c, sizeof(last));
        lastTick = nowTick;
    }
    return bits;
}

// ---- slice 1's freshness at a reading pass (post_prepare): the chain lines, and a stale slice 1 filled ----

bool closed_state(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out);
std::string pipeline_text(const void* pso) {
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(static_cast<ID3D12PipelineState*>(const_cast<void*>(pso))); it != vsHashes.end())
        h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    char t[64];
    std::snprintf(t, sizeof(t), "%p %016llx %016llx", pso, static_cast<unsigned long long>(h.first),
                  static_cast<unsigned long long>(h.second));
    return t;
}
// One line per (reader, room texture) each time its state (0 fresh, 1 stale and not filled, 2 stale and filled) or the
// reason changes: the route walked up its lineage too, so the log says why a fill was or wasn't possible.
SRWLOCK chainLock2 = SRWLOCK_INIT;
std::unordered_map<uint64_t, uint64_t> chainSaid;  // under chainLock2
void chain_say(const void* reader, ID3D12Resource* r, const SliceWrites& w, int state, SliceFill how,
               const char* notFilled, const void* used, const std::string& route) {
    const uint64_t key = reinterpret_cast<uint64_t>(reader) * 1099511628211ull ^ reinterpret_cast<uint64_t>(r);
    const uint64_t code = static_cast<uint64_t>(state) ^ reinterpret_cast<uint64_t>(state == 2 ? used : notFilled) << 2;
    AcquireSRWLockExclusive(&chainLock2);
    auto it = chainSaid.find(key);
    const bool changed = it == chainSaid.end() ? chainSaid.size() < 1024 : it->second != code;
    if (changed) chainSaid[key] = code;
    ReleaseSRWLockExclusive(&chainLock2);
    if (!changed) return;
    Room room{};
    room_of(r, &room);
    if (!state) {
        logf("d3d12 multiview: post: chain: %s reads room %p (fmt %d): slice 1 fresh", pipeline_text(reader).c_str(),
             static_cast<void*>(r), static_cast<int>(room.format));
        return;
    }
    const std::string writer = w.writer                 ? "pipeline " + pipeline_text(w.writer)
                               : w.why == kUnseenWriter ? std::string("an unseen writer")
                                                        : std::string("a copy or resolve");
    char tail[192];
    if (state == 2)
        std::snprintf(tail, sizeof(tail), "filled from %p (%s) before it", used, slice_fill_name(how));
    else
        std::snprintf(tail, sizeof(tail), "not filled: %s", notFilled ? notFilled : "?");
    logf(
        "d3d12 multiview: post: chain: %s reads room %p (fmt %d): slice 1 stale: slice 0 last written by %s kept "
        "single: %s; %s; its lineage: %s",
        pipeline_text(reader).c_str(), static_cast<void*>(r), static_cast<int>(room.format), writer.c_str(),
        w.why ? w.why : "?", tail, route.empty() ? "none" : route.c_str());
}
// A room texture's state for fill_walk: its format, samples and slice writes.
bool fill_node(const void* x, FillNode& n) {
    auto* r = static_cast<ID3D12Resource*>(const_cast<void*>(x));
    Room room{};
    if (!room_of(r, &room)) return false;
    n.samples = room.samples;
    n.format = room.format;
    AcquireSRWLockShared(&freshLock);
    if (const auto it = freshness.find(r); it != freshness.end()) n.w = it->second;
    ReleaseSRWLockShared(&freshLock);
    return true;
}
// A stale slice 1 filled on the reading pass's list, just before it, from its nearest fresh ancestor's slice 1
// (fill_walk: past stale ones; slice 0's writer can't be made on slice 1: NGX's, a per-eye dispatch's), a
// multisampled one resolved, one of the same samples copied. Last resort: this frame's room of its format that the
// stereo draws wrote on both slices (the lit scene, without the steps after it: no AA in the focus then). `route`: the
// ancestors walked, for the chain line.
SRWLOCK fillSayLock = SRWLOCK_INIT;
std::unordered_set<uint64_t> fillSaid;
bool fill_slice1(List* l, ListState& s, ID3D12Resource* r, const SliceWrites& w, SliceFill& how, const char*& why,
                 ID3D12Resource*& used, std::string& route) {
    how = SliceFill::kNone;
    used = nullptr;
    Room to{}, fr{};
    if (!room_of(r, &to)) return why = "no room texture now", false;
    const void* path[kFillHops] = {};
    uint32_t hops = 0;
    const char* walkWhy = nullptr;
    const void* found = fill_walk(r, w.from, to.samples, to.format, fill_node, path, hops, walkWhy);
    for (uint32_t i = 0; i < hops; ++i) {
        FillNode n;
        const bool known = fill_node(path[i], n);
        char step[96];
        std::snprintf(step, sizeof(step), "%s%p (fmt %d, slice 1 %s)", i ? " <- " : "", path[i],
                      known ? static_cast<int>(n.format) : -1, known && !slice1_stale(n.w) ? "fresh" : "stale");
        route += step;
    }
    bool lastResort = false;
    if (!found) {
        StereoWrite sw;
        AcquireSRWLockShared(&stereoLock);
        if (const auto it = stereoWrites.find(static_cast<int>(to.format)); it != stereoWrites.end()) sw = it->second;
        ReleaseSRWLockShared(&stereoLock);
        FillNode n;
        const uint64_t now = frames.load(std::memory_order_relaxed);
        if (sw.room && sw.room != r && sw.frame == now && fill_node(sw.room, n) && !slice1_stale(n.w) &&
            slice_fill(n.samples, n.format, to.samples, to.format) != SliceFill::kNone) {
            found = sw.room;
            lastResort = true;
            route += route.empty() ? "" : "; ";
            route += "last resort: this frame's stereo-drawn room of its format";
        } else {
            char t[160];
            std::snprintf(t, sizeof(t), "%sno stereo-drawn room of its format fresh this frame (%s)",
                          route.empty() ? "" : "; ",
                          !sw.room          ? "none seen"
                          : sw.room == r    ? "it is that room"
                          : sw.frame != now ? "the last drawn in an earlier frame"
                                            : "it is stale or doesn't copy");
            route += t;
        }
    }
    if (!found) return why = walkWhy, false;
    auto* from = static_cast<ID3D12Resource*>(const_cast<void*>(found));
    if (!room_of(from, &fr)) return why = "its source is no room texture now", false;
    how = slice_fill(fr.samples, fr.format, to.samples, to.format);
    if (how == SliceFill::kNone) return why = "its source's format or samples don't resolve or copy into it", false;
    if (how == SliceFill::kResolve && l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return why = "a resolve on a list that isn't a direct one", false;
    D3D12_RESOURCE_STATES ts{}, fs{};
    if (!state_in_list(s, r, 0, ts) && !closed_state(r, 0, ts)) return why = "its state isn't known", false;
    if (!state_in_list(s, from, 0, fs) && !closed_state(from, 0, fs))
        return why = "its source's state isn't known", false;
    // (a source in a write state, e.g. a render target at rest, is moved to the copy's source state and back: the
    // barrier orders its writes before the copy)
    const bool resolve = how == SliceFill::kResolve;
    const D3D12_RESOURCE_STATES dstOp = resolve ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
    const D3D12_RESOURCE_STATES srcOp =
        resolve ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
    const UINT d1 = subresource(0, 1, 0, to.mips, 2), s1 = subresource(0, 1, 0, fr.mips, 2);
    D3D12_RESOURCE_BARRIER to2[2] = {}, back[2] = {};
    UINT nb = 0;
    if (ts != dstOp) to2[nb++].Transition = {r, d1, ts, dstOp};
    if (fs != srcOp) to2[nb++].Transition = {from, s1, fs, srcOp};
    for (UINT i = 0; i < nb; ++i) {
        back[i] = to2[i];
        std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
    }
    if (nb && !safe_barriers(kSiteSliceFill, to2, nb)) return why = "safe validation refused its barriers", false;
    const DXGI_FORMAT f = readable(to.format);
    D3D12_TEXTURE_COPY_LOCATION dl{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        sl{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dl.SubresourceIndex = d1;
    sl.SubresourceIndex = s1;
    if (resolve ? !safe_resolve(kSiteSliceFill, r, d1, from, s1, f)
                : !safe_copy(kSiteSliceFill, dl, 0, 0, 0, sl, nullptr))
        return why = "safe validation refused it", false;
    {
        Own own;
        if (nb) barrierOriginal(l, nb, to2);
        if (resolve)
            resolveOriginal(l, r, d1, from, s1, f);
        else
            copyRegionOriginal(l, &dl, 0, 0, 0, &sl, nullptr);
        if (nb) barrierOriginal(l, nb, back);
    }
    const uint64_t seq = writeSeq.fetch_add(1) + 1;
    AcquireSRWLockExclusive(&freshLock);
    freshness[r].slice1 = seq;
    ReleaseSRWLockExclusive(&freshLock);
    graph_wrote(r, from);
    used = from;
    const uint64_t key = reinterpret_cast<uint64_t>(r) * 1099511628211ull ^ reinterpret_cast<uint64_t>(from);
    AcquireSRWLockExclusive(&fillSayLock);
    const bool first = fillSaid.size() < 256 && fillSaid.insert(key).second;
    ReleaseSRWLockExclusive(&fillSayLock);
    if (first)
        logf(
            "d3d12 multiview: post: room %p slice 1 filled from %p (%s, %s): its writer %s can't be made on slice 1: "
            "%s; walked: %s",
            static_cast<void*>(r), static_cast<void*>(from), slice_fill_name(how),
            lastResort ? "the last resort: this frame's stereo-drawn room of its format, the steps between skipped"
                       : (hops > 1 ? "its nearest fresh ancestor, the stale steps between skipped" : "its lineage"),
            w.writer ? ("pipeline " + pipeline_text(w.writer)).c_str()
                     : (w.why == kUnseenWriter ? "an unseen writer" : "a copy or resolve"),
            w.why ? w.why : "?", route.c_str());
    return true;
}
// A room texture a doubled (or final) pass reads: fresh, stale and filled, or stale (false: noted in the frame's pass
// graph with what the pass writes; post_frame holds the focus image if it feeds the final pass's image).
bool fresh_read(List* l, ListState& s, ID3D12Resource* r, const PassGraph::Stale& pass) {
    SliceWrites w;
    bool known = false;
    AcquireSRWLockShared(&freshLock);
    if (const auto it = freshness.find(r); it != freshness.end()) w = it->second, known = true;
    ReleaseSRWLockShared(&freshLock);
    if (!known || !slice1_stale(w)) {
        chain_say(s.gamePso, r, w, 0, SliceFill::kNone, nullptr, nullptr, std::string());
        return true;
    }
    SliceFill how = SliceFill::kNone;
    const char* notFilled = nullptr;
    ID3D12Resource* used = nullptr;
    std::string route;
    const bool filled = fill_slice1(l, s, r, w, how, notFilled, used, route);
    chain_say(s.gamePso, r, w, filled ? 2 : 1, how, notFilled, used, route);
    if (!filled) {
        PassGraph::Stale st = pass;
        st.reader = s.gamePso;
        st.room = r;
        AcquireSRWLockExclusive(&graphLock);
        graph.read_stale(st);
        ReleaseSRWLockExclusive(&graphLock);
    }
    return filled;
}

// A pass kept single that read the room: the frame's last one into a display format kept (or, none yet, any).
void note_single(ID3D12PipelineState* pso, ID3D12Resource* output, bool dispatch, const char* why, bool feeds = false) {
    const DXGI_FORMAT f = real_desc(output).Format;
    AcquireSRWLockExclusive(&post.singleLock);
    // (the writer of the final pass's input first, then a display-format output)
    if (feeds || (!post.single.feedsFinal && (display_referred(f) || !display_referred(post.single.format))))
        post.single = {pso, output, f, dispatch, why, feeds};
    ReleaseSRWLockExclusive(&post.singleLock);
}

// One descriptor of a remade table: a room texture's view as slice 1's, a veil's as ours, a pending hand-back's game
// output as our texture holding the upscaled focus view, any other copied from the CPU-heap slot it came from (still
// holding it) or made again from its record (its resource still alive).
bool remake_descriptor(const ViewRec& rec, uint32_t id, HeapRec& heap, UINT index, SIZE_T dst, PostVeil* veil,
                       ID3D12Resource* hand, const char*& why, ID3D12Resource* scene = nullptr,
                       ID3D12Resource* sceneInput = nullptr) {
    Room room;
    const D3D12_CPU_DESCRIPTOR_HANDLE to{dst};
    // A display tail texture outside the room (the chain off): ours in its place, read through a 2D view of its top mip
    // or written through a 2D UAV of mip 0 (ours has one mip); any other view refused (the eyes would show).
    if (rec.resource && (rec.kind == 1 || rec.kind == 2) && !room_of(rec.resource))
        if (ID3D12Resource* ours = tail_ours_of(rec.resource)) {
            if (rec.kind == 1) {
                if (!rec.hasDesc || rec.srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
                    rec.srv.Texture2D.MostDetailedMip != 0)
                    return why = "a display tail texture read through other than a 2D view of its top mip", false;
                D3D12_SHADER_RESOURCE_VIEW_DESC v{};
                v.Format = rec.srv.Format;
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                v.Shader4ComponentMapping = rec.srv.Shader4ComponentMapping;
                v.Texture2D = {0, 1, 0, 0.0f};
                if (!safe_srv(kSiteRemake, ours, &v))
                    return why = "safe validation refused our tail texture's view", false;
                srvOriginal(device.Get(), ours, &v, to);
                return true;
            }
            if (!rec.hasDesc || rec.uav.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D || rec.uav.Texture2D.MipSlice ||
                rec.counter)
                return why = "a display tail texture written through other than a 2D UAV of mip 0", false;
            D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
            v.Format = rec.uav.Format;
            v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            if (!safe_uav(kSiteRemake, ours, &v)) return why = "safe validation refused our tail texture's UAV", false;
            uavOriginal(device.Get(), ours, nullptr, &v, to);
            return true;
        }
    // The final pass's chosen input outside the room (a compute pass's output): read as our scene copy through a 2D
    // view of its top mip; any other view of it keeps the eyes (refused: the focus image would show them).
    if (scene && sceneInput && rec.kind == 1 && rec.resource == sceneInput && !room_of(rec.resource)) {
        if (!rec.hasDesc || rec.srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
            rec.srv.Texture2D.MostDetailedMip != 0)
            return why = "its chosen input isn't read through a 2D view of its top mip", false;
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = readable(scene->GetDesc().Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = rec.srv.Shader4ComponentMapping;
        v.Texture2D = {0, 1, 0, 0.0f};
        if (!safe_srv(kSiteRemake, scene, &v)) return why = "safe validation refused the scene copy's view", false;
        srvOriginal(device.Get(), scene, &v, to);
        return true;
    }
    // The final pass with the chain off: a colour room read at its top mip through a 2D view reads our scene copy
    // (atlas-size, the focus views where slice 1 has them); any other room read keeps its own slice 1 (logged).
    if (scene && rec.kind == 1 && rec.resource && room_of(rec.resource, &room)) {
        const bool colour = colour_rank(room.format) > 0;
        if (colour && rec.hasDesc && rec.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
            rec.srv.Texture2D.MostDetailedMip == 0) {
            D3D12_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = readable(scene->GetDesc().Format);
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Shader4ComponentMapping = rec.srv.Shader4ComponentMapping;
            v.Texture2D = {0, 1, 0, 0.0f};
            if (!safe_srv(kSiteRemake, scene, &v)) return why = "safe validation refused the scene copy's view", false;
            srvOriginal(device.Get(), scene, &v, to);
            return true;
        }
        if (say(kSaySceneKeep, 16))
            logf(
                "d3d12 multiview: post: final pass reads room %p (fmt %d, view dimension %d, top mip %u) through its "
                "own slice 1: %s",
                static_cast<void*>(rec.resource), static_cast<int>(room.format),
                rec.hasDesc ? static_cast<int>(rec.srv.ViewDimension) : -1,
                rec.hasDesc && rec.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D
                    ? rec.srv.Texture2D.MostDetailedMip
                    : 0u,
                !colour ? "not a colour format (depth, flags: as the stereo passes drew it)"
                        : "not a 2D view of its top mip (a multisampled or downsampled read)");
    }
    if (rec.kind == 1 && rec.resource && room_of(rec.resource, &room)) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v;
        if (!room_slice_view(rec, v)) return why = "a room view that doesn't fit its texture (no typed format)", false;
        if (!safe_srv(kSiteRemake, rec.resource, &v)) return why = "safe validation refused a remade view", false;
        srvOriginal(device.Get(), rec.resource, &v, to);
        return true;
    }
    if (rec.kind == 2 && rec.resource && room_of(rec.resource, &room)) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v = rec.uav;
        if (!rec.hasDesc || !slice_uav(v)) return why = "a room view that isn't a 2D one", false;
        if (!safe_uav(kSiteRemake, rec.resource, &v)) return why = "safe validation refused a remade view", false;
        uavOriginal(device.Get(), rec.resource, rec.counter, &v, to);
        return true;
    }
    if (veil) {
        if (!safe_srv(kSiteRemake, veil->ours.Get(), rec.hasDesc ? &rec.srv : nullptr))
            return why = "safe validation refused a remade view", false;
        srvOriginal(device.Get(), veil->ours.Get(), rec.hasDesc ? &rec.srv : nullptr, to);
        return true;
    }
    if (hand) {
        if (!safe_srv(kSiteRemake, hand, rec.hasDesc ? &rec.srv : nullptr))
            return why = "safe validation refused a remade view", false;
        srvOriginal(device.Get(), hand, rec.hasDesc ? &rec.srv : nullptr, to);
        return true;
    }
    if (rec.kind == 3) {
        if (!rec.hasDesc) return why = "a constant buffer view without a desc", false;
        cbvOriginal(device.Get(), &rec.cbv, to);
        return true;
    }
    if (const SIZE_T from = heap.origin[index].load(std::memory_order_relaxed)) {
        UINT at = 0;
        const std::shared_ptr<HeapRec> src = heap_at_cpu(from, at);
        if (src && src->ids[at].load(std::memory_order_relaxed) == id) {
            copySimpleOriginal(device.Get(), 1, to, {from}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            return true;
        }
    }
    const bool alive = (!rec.resource || is_live(rec.resource)) && (!rec.counter || is_live(rec.counter));
    if (!alive) return why = "a view of a resource whose lifetime we don't follow (made in the visible heap)", false;
    if (!rec.resource && !rec.hasDesc) return why = "a null view without a desc", false;
    if (rec.kind == 1 ? !safe_srv(kSiteRemake, rec.resource, rec.hasDesc ? &rec.srv : nullptr)
                      : !safe_uav(kSiteRemake, rec.resource, rec.hasDesc ? &rec.uav : nullptr))
        return why = "safe validation refused a remade view", false;
    if (rec.kind == 1)
        srvOriginal(device.Get(), rec.resource, rec.hasDesc ? &rec.srv : nullptr, to);
    else
        uavOriginal(device.Get(), rec.resource, rec.counter, rec.hasDesc ? &rec.uav : nullptr, to);
    return true;
}

// ---- F1b stage 3: the upscaler's inputs traced to their room textures, its focus outputs handed back ----

struct Lineage {
    ID3D12Resource* room = nullptr;
    int how = 0;
};
SRWLOCK lineageLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, Lineage> lineage;  // a texture outside the room -> the room texture it came from
void note_lineage(ID3D12Resource* made, ID3D12Resource* room, int how) {
    AcquireSRWLockExclusive(&lineageLock);
    Lineage& l = lineage[made];
    const bool changed = l.room != room || l.how != how;
    l = {room, how};
    ReleaseSRWLockExclusive(&lineageLock);
    if (changed && say(kSayLineage, 16))
        logf("d3d12 multiview: dlss: texture %p traced to room texture %p (%s)", static_cast<void*>(made),
             static_cast<void*>(room), how == 2 ? "copied from it" : "made by a pass that read it");
}

struct HandBack {
    ID3D12Resource* gameOutput = nullptr;  // (identity only)
    int eye = 0;
    ComPtr<ID3D12Resource> ours;
    D3D12_RESOURCE_STATES oursState = D3D12_RESOURCE_STATE_COMMON;
    uint64_t frame = 0;
};
std::mutex handLock;
std::vector<HandBack> pendingHands;
std::atomic<uint32_t> pendingCount{0};
bool hand_pending(ID3D12Resource* output, int eye, HandBack& out) {
    if (!pendingCount.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(handLock);
    for (const HandBack& h : pendingHands)
        if (h.gameOutput == output && h.eye == eye) return out = h, true;
    return false;
}
void hand_consumed(ID3D12Resource* output, int eye) {
    std::lock_guard<std::mutex> lock(handLock);
    for (auto it = pendingHands.begin(); it != pendingHands.end();)
        it = it->gameOutput == output && it->eye == eye ? pendingHands.erase(it) : std::next(it);
    pendingCount.store(static_cast<uint32_t>(pendingHands.size()));
}

// Our focus output into slice 1 of `room` at focus view `eye`: the room's slice 1 from `roomState` to a copy's and back.
bool write_focus(List* l, ID3D12Resource* room, D3D12_RESOURCE_STATES roomState, int eye, ID3D12Resource* ours,
                 D3D12_RESOURCE_STATES oursState) {
    Room r{};
    Geometry g;
    if (!room_of(room, &r) || r.samples != 1 || !geometry_now(g)) return false;
    const D3D12_RESOURCE_DESC od = ours->GetDesc();
    if (!copy_compatible(od.Format, r.format)) {
        if (say(kSayHandBack, 8))
            logf("d3d12 multiview: dlss: focus output fmt %d can't be copied into room texture %p fmt %d: dropped",
                 static_cast<int>(od.Format), static_cast<void*>(room), static_cast<int>(r.format));
        return false;
    }
    uint32_t rect[2][4];
    float density[2];
    focus_rects(g, rect, density);
    const UINT sub = subresource(0, 1, 0, r.mips, 2);
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    auto move = [&](ID3D12Resource* res, UINT s1, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES into) {
        if (from == into) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {res, s1, from, into};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    };
    move(room, sub, roomState, D3D12_RESOURCE_STATE_COPY_DEST);
    move(ours, 0, oursState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{room, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{ours, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.SubresourceIndex = sub;
    const D3D12_BOX box{
        0, 0, 0, std::min<UINT>(static_cast<UINT>(od.Width), rect[eye][2]), std::min<UINT>(od.Height, rect[eye][3]), 1};
    if (!safe_barriers(kSiteHandBack, to.data(), to.size()) ||
        !safe_copy(kSiteHandBack, dst, rect[eye][0], rect[eye][1], 0, src, &box))
        return false;
    Own own;
    if (!to.empty()) barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    copyRegionOriginal(l, &dst, rect[eye][0], rect[eye][1], 0, &src, &box);
    if (!back.empty()) barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    bump(kHandBacks);
    if (say(kSayHandBack, 8))
        logf("d3d12 multiview: dlss: focus view %d's upscaled image put into room texture %p's slice 1 (%ux%u at %u,0)",
             eye, static_cast<void*>(room), box.right, box.bottom, rect[eye][0]);
    return true;
}

// After a copy or a pass that moves a pending hand-back's game output into a room texture: ours goes there too. (A
// pass that reads it over one eye was made again reading ours instead, post_prepare: only a pass kept single, or one
// over the whole atlas, comes here; its own work on the output is then missing from the focus view, logged.)
void hand_back_from(List* l, ID3D12Resource* const* reads, uint32_t n, ID3D12Resource* room,
                    D3D12_RESOURCE_STATES roomState, bool afterPass) {
    if (!pendingCount.load(std::memory_order_relaxed) || !room || !room_of(room)) return;
    std::vector<HandBack> take;
    {
        std::lock_guard<std::mutex> lock(handLock);
        for (auto it = pendingHands.begin(); it != pendingHands.end();) {
            if (std::find(reads, reads + n, it->gameOutput) != reads + n) {
                take.push_back(std::move(*it));
                it = pendingHands.erase(it);
            } else {
                ++it;
            }
        }
        pendingCount.store(static_cast<uint32_t>(pendingHands.size()));
    }
    for (HandBack& h : take) {
        if (!write_focus(l, room, roomState, h.eye, h.ours.Get(), h.oursState)) {
            bump(kHandBacksDropped);
        } else if (afterPass && say(kSayHandBack, 16)) {
            logf(
                "d3d12 multiview: dlss: focus view %d's upscaled image copied into %p's slice 1 after the pass that "
                "read "
                "the game's output %p (that pass wasn't made again over its eye: its own work on the output is missing "
                "from the focus view)",
                h.eye, static_cast<void*>(room), static_cast<void*>(h.gameOutput));
        }
    }
}
void hand_back_after(List* l, ListState& s) {
    if (!s.handNew) return;
    s.handNew = false;
    if (pendingCount.load(std::memory_order_relaxed)) hand_back_from(l, s.handReads, 4, s.handOut, s.handState, true);
}

// Our upscaled focus view `h` at 0,0 of a texture of ours shaped as the game's output it stands for (the doubled pass
// reads that output by its viewport's coordinates, which start at 0,0 over a focus view). False with `why`.
ID3D12Resource* hand_texture(List* l, const HandBack& h, const char*& why) {
    const D3D12_RESOURCE_DESC game = real_desc(h.gameOutput);
    const D3D12_RESOURCE_DESC od = h.ours->GetDesc();
    if (game.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || game.SampleDesc.Count != 1 ||
        planar_format(game.Format) || !copy_compatible(od.Format, game.Format))
        return why = "a hand-back whose game output isn't a single-sample 2D texture of our output's format", nullptr;
    PostHand* t = nullptr;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        auto& slot = post.hands[h.gameOutput];
        if (slot && (slot->made.Width != game.Width || slot->made.Height != game.Height ||
                     slot->made.Format != game.Format || slot->made.MipLevels != game.MipLevels)) {
            bury(std::move(slot->ours));
            slot.reset();
        }
        if (!slot) {
            auto made = std::make_unique<PostHand>();
            made->made = game;
            D3D12_RESOURCE_DESC d = game;
            d.Flags = D3D12_RESOURCE_FLAG_NONE;
            d.Alignment = 0;
            d.DepthOrArraySize = 1;
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            Own own;
            if (!vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramHand)) {
                post.hands.erase(h.gameOutput);
                return why = "our hand-back texture left out (memory guard)", nullptr;
            }
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, made->state, nullptr,
                                                       IID_PPV_ARGS(&made->ours)))) {
                post.hands.erase(h.gameOutput);
                return why = "our hand-back texture refused", nullptr;
            }
            slot = std::move(made);
        }
        t = slot.get();
    }
    const D3D12_RESOURCE_STATES read =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    D3D12_RESOURCE_BARRIER b{};
    if (t->state != D3D12_RESOURCE_STATE_COPY_DEST) {
        b.Transition = {t->ours.Get(), 0, t->state, D3D12_RESOURCE_STATE_COPY_DEST};
        to.push_back(b);
    }
    if (h.oursState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition = {h.ours.Get(), 0, h.oursState, D3D12_RESOURCE_STATE_COPY_SOURCE};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    }
    b.Transition = {t->ours.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    back.push_back(b);
    D3D12_TEXTURE_COPY_LOCATION dst{t->ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{h.ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    const D3D12_BOX box{
        0, 0, 0, static_cast<UINT>(std::min<UINT64>(od.Width, game.Width)), std::min<UINT>(od.Height, game.Height), 1};
    if (!safe_barriers(kSiteHandTexture, to.data(), to.size()) || !safe_copy(kSiteHandTexture, dst, 0, 0, 0, src, &box))
        return why = "safe validation refused the hand-back texture's copy", nullptr;
    Own own;
    if (!to.empty()) barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
    barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    t->state = read;
    return t->ours.Get();
}

// ---- the slice probe: on sample frames, our doubled UAV dispatch checked against slice 0 ----
//
// The doubled passes reach slice 1 through Texture2DArray views of first slice 1 where the game's shaders declare a
// Texture2D / RWTexture2D (proven on WARP and NVIDIA only). On a sample frame, around one doubled dispatch: slice 0's
// focus-view area copied before and after ours (it must not change) and slice 1's after (it should differ from slice
// 0's), compared by a compute of ours, read back once the list has run. Slice 0 changed: stage 1 off for the session.

bool probe_wanted(const PostPlan& plan) {
    if (!plan.output || plan.outputMip || post_blocked() || !device) return false;
    std::lock_guard<std::mutex> lock(post.lock);
    return !post.probe && frames.load(std::memory_order_relaxed) >= post.nextProbe.load(std::memory_order_relaxed);
}

void probe_before(List* l, ListState& s, const PostPlan& plan, std::shared_ptr<Probe>& probe) {
    probe.reset();
    Room room{};
    Geometry g;
    if (!probe_wanted(plan) || !room_of(plan.output, &room) || room.samples != 1 || !geometry_now(g) || !probe_setup())
        return;
    const uint32_t w = std::min(2 * g.focusW, 2 * g.eyeW), h = std::min(g.focusH, g.eyeH);
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           w,
                           h,
                           1,
                           1,
                           room.format,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    device->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    if (!total || rowBytes < 4) return;
    auto made = std::make_shared<Probe>();
    made->output = plan.output;
    made->format = room.format;
    made->w = w;
    made->h = h;
    made->words = static_cast<uint32_t>(rowBytes / 4);
    made->frame = frames.load();
    if (!opts.executeHook) {  // (no submission seen: read kRingFrames frames on)
        made->value.store(made->frame + 1);
        made->queue.store(0);
    }
    {
        std::lock_guard<std::mutex> lock(post.lock);
        ProbeKit& k = post.kit;
        if (k.bytes != total) {
            Own own;
            const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK},
                up{D3D12_HEAP_TYPE_UPLOAD};
            D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                   0,
                                   total,
                                   1,
                                   1,
                                   1,
                                   DXGI_FORMAT_UNKNOWN,
                                   {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   D3D12_RESOURCE_FLAG_NONE};
            ProbeKit fresh;
            bool ok = vram_room_for(device.Get(), 4 * alloc_bytes(device.Get(), bd), kVramProbe) &&
                      SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                IID_PPV_ARGS(&fresh.before))) &&
                      SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                IID_PPV_ARGS(&fresh.after))) &&
                      SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                IID_PPV_ARGS(&fresh.slice1)));
            bd.Width = 256;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ok = ok && SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                 IID_PPV_ARGS(&fresh.result)));
            bd.Flags = D3D12_RESOURCE_FLAG_NONE;
            ok = ok && SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd,
                                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                 IID_PPV_ARGS(&fresh.readback)));
            fresh.zero = k.zero;
            if (ok && !fresh.zero) {
                void* z = nullptr;
                ok = SUCCEEDED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd,
                                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                               IID_PPV_ARGS(&fresh.zero))) &&
                     SUCCEEDED(fresh.zero->Map(0, nullptr, &z));
                if (ok) std::memset(z, 0, 256);
            }
            if (!ok) {
                if (say(kSayProbe, 2)) log_line("d3d12 multiview: post: slice probe: our buffers refused (no probe)");
                post.nextProbe.store(frames.load() + kProbeEvery);
                return;
            }
            fresh.bytes = total;
            for (ComPtr<ID3D12Resource>* old :
                 {std::addressof(k.before), std::addressof(k.after), std::addressof(k.slice1), std::addressof(k.result),
                  std::addressof(k.readback)})
                if (*old) bury(std::move(*old));  // (ComPtr's & is its own)
            k = std::move(fresh);
        }
        // (probe_after's copies, slice 0's and slice 1's, checked here too: a probe once begun is always read)
        const D3D12_BOX whole{0, 0, 0, w, h, 1};
        bool fine = true;
        for (const UINT sub : {subresource(0, 0, 0, room.mips, 2), subresource(0, 1, 0, room.mips, 2)}) {
            D3D12_TEXTURE_COPY_LOCATION into{k.before.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                from{plan.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            into.PlacedFootprint = fp;
            from.SubresourceIndex = sub;
            D3D12_RESOURCE_BARRIER t{};
            t.Transition = {plan.output, sub, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            fine = fine && safe_barriers(kSiteProbe, &t, 1) && safe_copy(kSiteProbe, into, 0, 0, 0, from, &whole);
        }
        if (!fine) {
            post.nextProbe.store(frames.load() + kProbeEvery);
            return;
        }
        post.probe = made;
    }
    // Slice 0's focus-view area as the game's dispatch left it (the output in the UAV state it was written in).
    const UINT sub0 = subresource(0, 0, 0, room.mips, 2);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {plan.output, sub0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    Own own;
    barrierOriginal(l, 1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{post.kit.before.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
        src{plan.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.PlacedFootprint = fp;
    src.SubresourceIndex = sub0;
    const D3D12_BOX box{0, 0, 0, w, h, 1};
    copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    barrierOriginal(l, 1, &b);
    s.probes.push_back(made);
    probe = made;
}

void probe_after(List* l, ListState& s, const PostPlan& plan, std::shared_ptr<Probe>& probe) {
    Room room{};
    if (!room_of(plan.output, &room)) return;
    const UINT sub0 = subresource(0, 0, 0, room.mips, 2), sub1 = subresource(0, 1, 0, room.mips, 2);
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           probe->w,
                           probe->h,
                           1,
                           1,
                           room.format,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    device->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
    ProbeKit& k = post.kit;  // (one probe in flight: its kit isn't replaced until it is read)
    D3D12_RESOURCE_BARRIER b[6] = {};
    b[0].Transition = {plan.output, sub0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[1].Transition = {plan.output, sub1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    Own own;
    barrierOriginal(l, 2, b);
    const D3D12_BOX box{0, 0, 0, probe->w, probe->h, 1};
    ID3D12Resource* into[2] = {k.after.Get(), k.slice1.Get()};
    const UINT from[2] = {sub0, sub1};
    for (int i = 0; i < 2; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst{into[i], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            src{plan.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.PlacedFootprint = fp;
        src.SubresourceIndex = from[i];
        copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
    }
    for (int i = 0; i < 2; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b[2].Transition = {k.before.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    b[3].Transition = {k.after.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    b[4].Transition = {k.slice1.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    barrierOriginal(l, 5, b);
    l->CopyBufferRegion(k.result.Get(), 0, k.zero.Get(), 0, 256);
    b[5].Transition = {k.result.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    barrierOriginal(l, 1, &b[5]);
    psoOriginal(l, post.probePso.Get());
    computeRootSigOriginal(l, post.probeRoot.Get());
    computeSrvOriginal(l, 0, k.before->GetGPUVirtualAddress());
    computeSrvOriginal(l, 1, k.after->GetGPUVirtualAddress());
    computeSrvOriginal(l, 2, k.slice1->GetGPUVirtualAddress());
    computeUavOriginal(l, 3, k.result->GetGPUVirtualAddress());
    const UINT c[4] = {probe->words, fp.Footprint.RowPitch, probe->h, 0};
    computeConstsOriginal(l, 4, 4, c, 0);
    dispatchOriginal(l, probe->h, 1, 1);
    D3D12_RESOURCE_BARRIER e[4] = {};
    e[0].Transition = {k.result.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    e[1].Transition = {k.before.Get(), 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
    e[2].Transition = {k.after.Get(), 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
    e[3].Transition = {k.slice1.Get(), 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
    barrierOriginal(l, 4, e);
    l->CopyBufferRegion(k.readback.Get(), 0, k.result.Get(), 0, 8);
    std::swap(e[0].Transition.StateBefore, e[0].Transition.StateAfter);
    e[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    e[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    barrierOriginal(l, 1, e);
    restore_compute(l, s);
}

// A probe whose list was reset unsubmitted: never read (the next sample frame takes another).
void drop_probe(const std::shared_ptr<Probe>& p) {
    bool check = false;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        if (post.probe == p) post.probe.reset();
        if (post.check == p) post.check.reset(), check = true;
    }
    if (!check) return;
    post.checkDue.store(true);  // (the next one recorded at once)
    if (say(kSayCheckDrop, 16))
        logf(
            "d3d12 multiview: check: the readback recorded at frame %llu dropped: the list it was recorded on was "
            "reset without being submitted; the next one recorded",
            static_cast<unsigned long long>(p->frame));
}

// Each frame: a probe whose list has run, read and judged.
void probe_frame() {
    std::shared_ptr<Probe> p;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        p = post.probe;
    }
    if (!p) return;
    const int q = p->queue.load(std::memory_order_acquire);
    if (q < 0 || q >= static_cast<int>(DescriptorRing::kQueues)) return;
    uint64_t done[DescriptorRing::kQueues];
    completed_values(done);
    if (done[q] < p->value.load(std::memory_order_acquire)) return;
    uint32_t counts2[2] = {};
    {
        std::lock_guard<std::mutex> lock(post.lock);
        void* m = nullptr;
        const D3D12_RANGE r{0, 8};
        if (post.kit.readback && SUCCEEDED(post.kit.readback->Map(0, &r, &m))) {
            std::memcpy(counts2, m, 8);
            const D3D12_RANGE none{0, 0};
            post.kit.readback->Unmap(0, &none);
        }
        post.probe.reset();
        post.nextProbe.store(frames.load() + kProbeEvery);
    }
    const uint64_t words = static_cast<uint64_t>(p->words) * p->h;
    post.lastChanged.store(counts2[0]);
    post.lastDiffers.store(counts2[1]);
    const uint32_t n = post.probesDone.fetch_add(1) + 1;
    bump(kSliceProbes);
    if (counts2[0]) {
        bump(kSliceProbeFails);
        post.block.store(2);
        logf(
            "d3d12 multiview: post: slice probe %u on %p (fmt %d, %ux%u): our doubled dispatch changed %u of %llu "
            "words of slice 0 -> CHECK (its slice-1 views reach slice 0 on this GPU): stage 1 off for the session, "
            "the focus image held",
            n, static_cast<void*>(p->output), static_cast<int>(p->format), p->w, p->h, counts2[0],
            static_cast<unsigned long long>(words));
        return;
    }
    if (!counts2[1]) post.probesInconclusive.fetch_add(1);
    if (n <= 4 || !counts2[1])
        logf(
            "d3d12 multiview: post: slice probe %u on %p (fmt %d, %ux%u): slice 0 unchanged by our dispatch (0 of "
            "%llu words), slice 1 differs from it in %u -> %s",
            n, static_cast<void*>(p->output), static_cast<int>(p->format), p->w, p->h,
            static_cast<unsigned long long>(words), counts2[1],
            counts2[1] ? "PASS" : "PASS for slice 0, slice 1 not told apart (a uniform image?)");
}

bool final_texture(const Geometry& g, const PlainRtv& target, PostPlan& plan, const char*& why);
void note_final(ID3D12PipelineState* pso, uint32_t roomSrv, const PlainRtv& target, const char* why);
// A kept-single pass's lineage for one room output (its mip 0): the room it read most like it, of its format first,
// then the most colour-like of one that copies into it (never itself). A draw's targets' mip isn't recorded: only an
// output of one mip.
void note_final_target(const PlainRtv& target);
ID3D12Resource* lineage_read(ID3D12Resource* output, ID3D12Resource* const* read, uint32_t n, bool draw) {
    Room out{};
    if (!output || !room_of(output, &out) || (draw && out.mips != 1)) return nullptr;
    ID3D12Resource* best = nullptr;
    int bestScore = 0;
    for (uint32_t i = 0; i < n; ++i) {
        Room in{};
        if (read[i] == output || !room_of(read[i], &in) || !copy_compatible(in.format, out.format)) continue;
        const int score = (in.format == out.format ? 100 : 0) + colour_rank(in.format) + 1;
        if (score > bestScore) bestScore = score, best = read[i];
    }
    return best;
}
void msaa_resolve_seen(const ListState& s, ID3D12Resource* ms, ID3D12Resource* out, const UINT (&groups)[3]) {
    const unsigned long long cs = cs_hash(s.gamePso);
    msaaResolveCs.store(cs, std::memory_order_relaxed);
    static std::mutex saidLock;
    static SeenOnce<unsigned long long, 16> resolvesSaid;
    {
        std::lock_guard<std::mutex> lock(saidLock);
        if (!resolvesSaid.first(cs)) return;
    }
    Room room{};
    room_of(ms, &room);
    const D3D12_RESOURCE_DESC od = real_desc(out);
    uint32_t n[3] = {};
    threads_of(s.gamePso, n);
    logf(
        "d3d12 multiview: post: the game's MSAA resolve: pipeline %p (cs %016llx, %ux%ux%u threads), groups %ux%ux%u, "
        "reads room %p (fmt %d, %u samples), writes %p (%llux%u fmt %d, not a room); its bindings: %s",
        static_cast<void*>(s.gamePso), cs, n[0], n[1], n[2], groups[0], groups[1], groups[2], static_cast<void*>(ms),
        static_cast<int>(room.format), room.samples, static_cast<void*>(out), static_cast<unsigned long long>(od.Width),
        od.Height, static_cast<int>(od.Format), ao_binds(s, nullptr, true).text.c_str());
}
bool post_prepare(List* l, ListState& s, bool dispatch, uint32_t vertices, uint32_t instances, const UINT (&groups)[3],
                  PostPlan& plan, bool finalPass) {
    // (post_after checked `passing` and holds it now; plan.perEyeMay: where it stops before its verdict, a scene draw
    // goes on to stage 2 as before)
    plan.perEyeMay = true;
    if (!(opts.stages & kStagePost) || ownCalls || !is_active() || !device || !s.gamePso) return false;
    // (the chain off: a full-screen draw into one target that isn't a room: the pass graph's, a display tail's)
    const bool plainTarget = !dispatch && !finalPass && !s.roomTargets && s.plainRt.resource && !opts.postChain &&
                             full_screen_draw(vertices, instances);
    if (!dispatch && !finalPass && !plainTarget &&
        (!s.roomTargets || s.otherRts || !full_screen_draw(vertices, instances)))
        return false;  // (no room target, or a scene draw: per-eye territory)
    // (the chain off: a pass into a room or a texture of the final pass's display tail is made again, final_tail; a
    // dispatch's, by the UAV it writes, below)
    bool tailPass = !opts.postChain && !finalPass && !dispatch &&
                    (plainTarget ? tail_pass(&s.plainRt.resource, 1) : tail_pass(s.targetRooms, s.targetRoomsN));
    const bool tailMaybe = !opts.postChain && dispatch && tail_any();
    ID3D12Resource* tailUav = nullptr;  // (a dispatch's UAV write of a display tail texture outside the room)
    bool tailRoomUav = false;           // (... of a display tail room)
    Geometry g;
    if (!geometry_now(g)) return false;
    ID3D12RootSignature* root = dispatch ? s.computeRoot : s.gfxRoot;
    const std::shared_ptr<const RootShape> shape = root ? shape_of(root) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape || !step) return false;
    plan.perEyeMay = false;
    flush_writes(s);  // (the draws before it: written before it reads)
    if (post_blocked()) {
        bump(kPostSingle);
        s.postWhy = "stage 1 off for the session";
        return false;
    }
    const UINT64* tables = dispatch ? s.computeTables : s.gfxTables;
    PassTally t;
    t.rootUav = (dispatch ? s.computeUavSet : s.gfxUavSet) != 0;
    t.directHeap = shape->directHeap;
    // (the final pass, a display tail pass into a texture outside the room: their target ours in the focus pass)
    t.roomTarget = finalPass || (!dispatch && s.roomRts > 0) || (plainTarget && tailPass);
    t.roomDepth = !dispatch && s.dsRoom;
    t.otherTarget = !finalPass && !dispatch && s.otherRts > 0 && !(plainTarget && tailPass);
    // The eye a draw's one viewport is over (a pending hand-back of that eye's is read as ours), else -1.
    int passEye = -1;
    if (!dispatch && s.vpN == 1) eye_of_viewport(g, s.vps[0], passEye);
    struct Use {
        UINT param = 0, base = 0;
        std::shared_ptr<HeapRec> heap;
    };
    Use uses[8];
    uint32_t nUses = 0;
    struct VeilUse {
        ViewRec rec;
        PostVeil* veil = nullptr;
    };
    std::vector<VeilUse> veils;
    struct HandUse {
        HandBack hand;
        ID3D12Resource* ours = nullptr;
    };
    std::vector<HandUse> hands;
    ID3D12Resource* output = dispatch ? nullptr : s.rtFirst;
    UINT outputMip = 0;
    int outputRank = -1;
    ID3D12Resource* roomRead[8] = {};  // (stage 3: the room textures it read, the texture it wrote)
    DXGI_FORMAT roomReadFormat[8] = {};
    ID3D12Resource* roomUavs[8] = {};  // (the room textures it writes: their slice 1 written with it, or not)
    UINT roomUavMip[8] = {};
    const void* reads[16] = {};  // (the pass graph: every texture it reads, every texture it writes)
    const void* writes[6] = {};
    uint32_t nReads = 0, nWrites = 0;
    ID3D12Resource* msRead = nullptr;  // (a multisampled room texture it reads: a single-sample output is its resolve)
    // (the final pass: every 2D texture it reads, rooms or not, by its view's format; the atlas-size ones outside the
    // room: one of them may be the input fed from the scene colour)
    ID3D12Resource* texRead[8] = {};
    DXGI_FORMAT texReadFormat[8] = {};
    uint32_t nTexRead = 0;
    const void* atlasOtherRes[8] = {};
    uint32_t nAtlasOther = 0;
    uint32_t nRoomRead = 0, nHandReads = 0, nOtherTex = 0, nRoomUav = 0;
    ID3D12Resource* otherTex = nullptr;
    std::memset(s.handReads, 0, sizeof(s.handReads));
    for (UINT i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& ts = shape->params[i];
        if (!ts.table || ts.sampler || !tables[i]) continue;
        if (ts.unbounded) {
            ++t.unbounded;
            if (ts.unboundedUav) ++t.unboundedUav;
            continue;
        }
        UINT base = 0;
        std::shared_ptr<HeapRec> heap = heap_at_gpu(tables[i], base);
        bool swap = false;
        for (uint32_t k = 0; k < ts.count; ++k) {
            if (!(ts.used >> k & 1)) continue;
            ViewRec rec;
            if (!heap || base + k >= heap->count || !rec_of(heap->ids[base + k].load(std::memory_order_relaxed), rec)) {
                ++t.unrecorded;
                continue;
            }
            Room room{};
            const bool isRoom = rec.resource && room_of(rec.resource, &room);
            if (rec.kind == 1 && isRoom && room.samples > 1) msRead = rec.resource;
            if (rec.kind == 2 && isRoom && nRoomUav < 8 &&
                std::find(roomUavs, roomUavs + nRoomUav, rec.resource) == roomUavs + nRoomUav) {
                roomUavMip[nRoomUav] = rec.hasDesc && rec.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D
                                           ? rec.uav.Texture2D.MipSlice
                                           : 0;
                roomUavs[nRoomUav++] = rec.resource;
            }
            if (rec.kind == 1 && rec.resource && nReads < 16 &&
                std::find(reads, reads + nReads, rec.resource) == reads + nReads)
                reads[nReads++] = rec.resource;
            if (rec.kind == 2 && rec.resource) note_any_write(s, rec.resource);
            if (rec.kind == 2 && rec.resource && nWrites < 6 &&
                std::find(writes, writes + nWrites, rec.resource) == writes + nWrites)
                writes[nWrites++] = rec.resource;
            if ((finalPass || tailPass || tailMaybe) && rec.kind == 1 && rec.resource &&
                rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D && nTexRead < 8 &&
                std::find(texRead, texRead + nTexRead, rec.resource) == texRead + nTexRead) {
                texReadFormat[nTexRead] =
                    rec.hasDesc && rec.srv.Format != DXGI_FORMAT_UNKNOWN ? rec.srv.Format : rec.format;
                texRead[nTexRead++] = rec.resource;
                if (!isRoom && !opts.postChain) swap = true;  // (its table remade: the input may be swapped)
            }
            if (rec.kind == 1 && isRoom && nRoomRead < 8 &&
                std::find(roomRead, roomRead + nRoomRead, rec.resource) == roomRead + nRoomRead) {
                roomReadFormat[nRoomRead] = room.format;
                roomRead[nRoomRead++] = rec.resource;
            } else if (rec.kind == 1 && rec.resource && !isRoom && nHandReads < 4) {
                s.handReads[nHandReads++] = rec.resource;
            }
            if (rec.kind == 2 && rec.resource && !isRoom && rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                otherTex = rec.resource;
                ++nOtherTex;
            }
            HandBack hand;
            if (rec.kind == 1 && isRoom) {
                D3D12_SHADER_RESOURCE_VIEW_DESC v = rec.srv;
                ++(rec.hasDesc && slice_srv(v) ? t.roomSrv : t.badView);
                swap = true;
            } else if (rec.kind == 1 && rec.resource && (finalPass || tailPass || tailMaybe) &&
                       tail_ours_of(rec.resource)) {
                ++t.roomSrv;  // (a display tail texture outside the room: read as ours, remake_descriptor)
                swap = true;
            } else if (rec.kind == 1 && rec.resource && passEye >= 0 && (opts.stages & kStageDlss) &&
                       hand_pending(rec.resource, passEye, hand)) {
                ++t.hands;
                swap = true;
                if (std::none_of(hands.begin(), hands.end(),
                                 [&](const HandUse& u) { return u.hand.gameOutput == rec.resource; }))
                    hands.push_back({hand, nullptr});
            } else if (rec.kind == 1 && rec.resource && rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                       veil_level(rec.w, rec.h, 2 * g.eyeW, g.eyeH)) {
                ++t.veils;
                swap = true;
                if (std::none_of(veils.begin(), veils.end(),
                                 [&](const VeilUse& u) { return u.rec.resource == rec.resource; }))
                    veils.push_back({rec, nullptr});
            } else if (rec.kind == 1) {
                ++t.otherSrv;
                if (rec.resource && rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D && rec.w == 2 * g.eyeW &&
                    rec.h == g.eyeH) {
                    ++t.atlasOther;
                    if (nAtlasOther < 8) atlasOtherRes[nAtlasOther++] = rec.resource;
                }
            } else if (rec.kind == 2 && isRoom) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC v = rec.uav;
                ++(rec.hasDesc && slice_uav(v) ? t.roomUav : t.badView);
                if (tailMaybe && tail_pass(&rec.resource, 1)) tailRoomUav = true;
                const UINT mip = rec.hasDesc && rec.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D
                                     ? rec.uav.Texture2D.MipSlice
                                     : 0;
                t.uavMipLo = std::min<uint32_t>(t.uavMipLo, mip);
                t.uavMipHi = std::max<uint32_t>(t.uavMipHi, mip);
                swap = true;
                if (dispatch && colour_rank(room.format) > outputRank) {
                    outputRank = colour_rank(room.format);
                    output = rec.resource;
                    outputMip = rec.hasDesc && rec.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D
                                    ? rec.uav.Texture2D.MipSlice
                                    : 0;
                }
            } else if (rec.kind == 2 && rec.resource && tailMaybe && rec.dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                       tail_pass(&rec.resource, 1)) {
                ++t.roomUav;  // (a display tail texture outside the room: written as ours, remake_descriptor)
                swap = true;
                tailUav = rec.resource;
            } else if (rec.kind == 2) {
                ++t.otherUav;
                if (!rec.resource || (rec.w <= 1 && rec.h <= 1)) ++t.dummyUav;
                if (t.otherUav == 1) {
                    t.otherUavRes = rec.resource;
                    t.otherUavW = rec.w;
                    t.otherUavH = rec.h;
                }
            }
        }
        if (swap) {
            if (nUses == 8 || !heap || !heap->tail) {
                ++(heap && !heap->tail ? t.noTail : t.unrecorded);  // (nowhere to remake it)
                continue;
            }
            uses[nUses++] = {i, base, heap};
        }
    }
    s.writesKnown = !t.unrecorded && !t.unboundedUav && !t.directHeap && !t.rootUav;
    if (tailMaybe && (tailUav || tailRoomUav)) tailPass = true;
    // (the chain off: a final pass whose only image is a display-referred atlas-size texture outside the room is a
    // display tail's candidate: final_tail decides, not "reads no room texture")
    if (finalPass && !opts.postChain && !t.roomSrv && !t.veils && !t.hands)
        for (uint32_t i = 0; i < nTexRead; ++i)
            if (!room_of(texRead[i]) && display_referred(texReadFormat[i]) && is_live(texRead[i]) &&
                real_desc(texRead[i]).Width == 2ull * g.eyeW && real_desc(texRead[i]).Height == g.eyeH) {
                ++t.roomSrv;
                break;
            }
    // A dispatch reading a multisampled room and writing a texture that isn't one: the game's own MSAA resolve (ACE's
    // reads two MSAA rooms and a history): its shader named, once each, with every binding (for the focus MSAA path).
    if (dispatch && msRead && otherTex) msaa_resolve_seen(s, msRead, otherTex, groups);
    // The pass graph: what it writes from what it reads (the final pass: the root; a draw: its targets).
    if (finalPass) {
        nWrites = 0;
        writes[nWrites++] = final_root();
    } else if (!dispatch) {
        for (uint32_t i = 0; i < s.targetRoomsN && nWrites < 6; ++i)
            if (std::find(writes, writes + nWrites, s.targetRooms[i]) == writes + nWrites)
                writes[nWrites++] = s.targetRooms[i];
        if (s.rtFirst && nWrites < 6 && std::find(writes, writes + nWrites, s.rtFirst) == writes + nWrites)
            writes[nWrites++] = s.rtFirst;
        if (plainTarget && nWrites < 6) writes[nWrites++] = s.plainRt.resource;
    }
    if (nReads) {
        AcquireSRWLockExclusive(&graphLock);
        for (uint32_t o = 0; o < nWrites; ++o)
            for (uint32_t i = 0; i < nReads; ++i) graph.wrote(writes[o], reads[i]);
        ReleaseSRWLockExclusive(&graphLock);
    }
    if (finalPass) {
        SubmittedLayout seen;
        if (submitted_layout(s.finalTarget.resource, seen)) note_final_target(s.finalTarget);
    }
    ID3D12Resource* sceneTex = nullptr;  // (the chain off, the final pass: our scene copy, its colour reads' source)
    ID3D12Resource* sceneRoom = nullptr;
    ID3D12Resource* sceneInput = nullptr;  // (... the input fed from it: rooms or not)
    const PostVerdict verdict = post_verdict(t, dispatch);
    const char* why = verdict == PostVerdict::kDouble ? nullptr : post_verdict_name(verdict);
    plan.perEyeMay = verdict != PostVerdict::kDouble && per_eye_may_take(verdict);
    // The chain off: a pass that would be doubled stays single (its reads and writes are in the pass graph above: the
    // scene colour's lineage); only the final pass is made again.
    const bool chainOff = !opts.postChain;
    if (!why && !finalPass && chainOff && !tailPass)
        why = "the post chain off (ace_multiview_post_chain=0): only the final pass is made again";
    int transient = -1;  // (a Transient: the focus image held while it lasts)
    if (!why && l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        why = "on a compute (or copy) list: async compute kept single";
    if (!why && finalPass) {  // (its viewport over the submitted image mapped to the atlas the room is laid out in)
        SubmittedLayout lay;
        D3D12_VIEWPORT atlasVp{};
        why = final_target_why(s.finalTarget.samples, s.finalTarget.format);
        if (!why && !submitted_layout(s.finalTarget.resource, lay))
            why = "its target is a swap chain image not submitted as a projection view last frame";
        if (!why && s.vpN != 1) why = "it sets more than one viewport";
        if (!why) why = final_viewport(g, lay, s.vps[0], s.finalTarget.w, s.finalTarget.h, atlasVp);
        if (!why && !post_draw_area(g, atlasVp, plan.vp, plan.sc)) why = "no focus views to draw into";
        if (!why) final_texture(g, s.finalTarget, plan, why);
        if (!why) note_path(s.gamePso);
        // (a display-referred input: its display tail made again reads the scene copy; the final pass their slice 1)
        bool tailLive = false;
        if (!why && chainOff && !finalRoomsOnly.load(std::memory_order_relaxed) &&
            !tailOff.load(std::memory_order_relaxed))
            why = final_tail(texRead, texReadFormat, nTexRead, tailLive);
        plan.tailLive = tailLive;
        if (!why && chainOff && !tailLive)
            why = finalRoomsOnly.load(std::memory_order_relaxed)
                      ? final_scene(roomRead, roomReadFormat, nRoomRead, sceneTex, sceneRoom, sceneInput)
                      : final_scene(texRead, texReadFormat, nTexRead, sceneTex, sceneRoom, sceneInput);
        if (!why) plan.sceneTex = sceneTex;
        if (!why && sceneInput && !room_of(sceneInput)) {
            // (fed from the scene copy: not a veil to resample, not an atlas-size read in the eye layout)
            veils.erase(std::remove_if(veils.begin(), veils.end(),
                                       [&](const VeilUse& v) { return v.rec.resource == sceneInput; }),
                        veils.end());
            uint32_t left = 0;
            for (uint32_t i = 0; i < nAtlasOther; ++i) left += atlasOtherRes[i] != sceneInput ? 1 : 0;
            t.atlasOther = left;
        }
    } else if (!why && !dispatch && !(s.vpN == 1 && post_draw_area(g, s.vps[0], plan.vp, plan.sc))) {
        why = "its viewport isn't the atlas or one eye (kept single)";
    }
    // The display tail's first pass (the tonemap: it reads an HDR image): that read fed from the scene copy, as the
    // final pass's is without a tail; the others read the tail rooms' slice 1.
    if (!why && tailPass) {
        int rank = 0;
        DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN;
        for (uint32_t i = 0; i < nTexRead; ++i)
            if (colour_rank(texReadFormat[i]) > rank) rank = colour_rank(texReadFormat[i]), f = texReadFormat[i];
        if (rank > 0 && !display_referred(f)) {
            why = final_scene(texRead, texReadFormat, nTexRead, sceneTex, sceneRoom, sceneInput,
                              "the display tail's first pass");
            if (!why) plan.sceneTex = sceneTex;
            if (!why && sceneInput && !room_of(sceneInput)) {
                veils.erase(std::remove_if(veils.begin(), veils.end(),
                                           [&](const VeilUse& v) { return v.rec.resource == sceneInput; }),
                            veils.end());
                uint32_t left = 0;
                for (uint32_t i = 0; i < nAtlasOther; ++i) left += atlasOtherRes[i] != sceneInput ? 1 : 0;
                t.atlasOther = left;
            }
        }
    }
    // A display tail pass into a texture outside the room: made again into ours (its RTV, or its UAV for a dispatch).
    if (!why && tailPass && (plainTarget || tailUav)) {
        ID3D12Resource* node = plainTarget ? s.plainRt.resource : tailUav;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
        const char* oursWhy = nullptr;
        if (ID3D12Resource* ours = tail_ours_for(g, node, plainTarget ? s.plainRt.format : DXGI_FORMAT_UNKNOWN,
                                                 plainTarget ? &rtv : nullptr, oursWhy)) {
            plan.tailNode = node;
            plan.tailOurs = ours;
            plan.tailOursRtv = rtv;
            plan.tailOursUav = !plainTarget;
        } else {
            why = oursWhy;
        }
    }
    if (!why && dispatch) {
        uint32_t n[3];
        DispatchCut cut;
        const uint32_t gr[3] = {groups[0], groups[1], groups[2]};
        if (!threads_of(s.gamePso, n)) {
            why = "its numthreads unknown (no PSV0 of validator 1.6 on, or its creation unseen: kept single)";
            transient = kTrThreads;
        } else if (!dispatch_cut(gr, n, 2 * g.eyeW, g.eyeH, 2 * g.focusW, g.focusH, cut)) {
            why = cut.why;
        } else {
            std::memcpy(plan.groups, cut.groups, sizeof(plan.groups));
        }
    }
    // Slice 1's freshness (the chain on): every room texture it reads must have slice 1 as fresh as slice 0. A stale one
    // is filled from its lineage just before; else the focus image is held. The pass is still made again (kept single,
    // its own outputs would go stale in turn). The chain off: the final pass's colour reads are the scene copy.
    if (!why && !chainOff) {
        PassGraph::Stale pass;
        std::copy(writes, writes + nWrites, pass.outs);
        pass.nOuts = nWrites;
        for (uint32_t i = 0; i < nRoomRead; ++i)
            if (!fresh_read(l, s, roomRead[i], pass)) post.stale.fetch_add(1, std::memory_order_relaxed);
    }
    // The veils first (our dispatch changes the compute state, put back), then the hand-backs, then the remade tables.
    for (VeilUse& v : veils) {
        if (why) break;
        if (!nUses) {
            why = "no heap tail";
            break;
        }
        const char* veilWhy = nullptr;
        if (!resample_veil(l, s, v.rec, g, uses[0].heap, v.veil, veilWhy, transient)) why = veilWhy;
    }
    for (HandUse& h : hands) {
        if (why) break;
        const char* handWhy = nullptr;
        if (!(h.ours = hand_texture(l, h.hand, handWhy))) {
            why = handWhy;
            transient = kTrHand;
        }
    }
    plan.nSwaps = 0;
    for (uint32_t u = 0; u < nUses && !why; ++u) {
        const TableShape& ts = shape->params[uses[u].param];
        HeapRec& heap = *uses[u].heap;
        uint32_t at = 0;
        if (!ring_take(s, uses[u].heap, ts.count, at)) {
            bump(kPostRingFull);
            why = "our heap tail is full (slots still in flight)";
            transient = kTrRing;
            break;
        }
        Own own;
        for (uint32_t k = 0; k < ts.count && !why; ++k) {
            if (!(ts.used >> k & 1)) continue;
            const UINT index = uses[u].base + k;
            const uint32_t id = heap.ids[index].load(std::memory_order_relaxed);
            ViewRec rec;
            rec_of(id, rec);
            PostVeil* veil = nullptr;
            ID3D12Resource* hand = nullptr;
            for (const VeilUse& v : veils)
                if (rec.kind == 1 && v.rec.resource == rec.resource && !room_of(rec.resource)) veil = v.veil;
            for (const HandUse& h : hands)
                if (rec.kind == 1 && h.hand.gameOutput == rec.resource) hand = h.ours;
            const char* slotWhy = nullptr;
            if (!remake_descriptor(rec, id, heap, index,
                                   heap.cpu + static_cast<SIZE_T>(heap.count + at + k) * heap.step, veil, hand, slotWhy,
                                   sceneTex, sceneInput))
                why = slotWhy;
        }
        plan.swaps[plan.nSwaps++] = {uses[u].param, heap.gpu + static_cast<UINT64>(heap.count + at) * heap.step};
    }
    if (finalPass)
        note_final(s.gamePso, t.roomSrv, s.finalTarget, why);
    else
        note_post(s.gamePso, dispatch, why ? why : post_verdict_name(PostVerdict::kDouble), t, groups);
    s.handOut = output;
    s.handState = dispatch ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
    s.handNew = true;
    // Stage 3: a dispatch kept single that wrote one texture outside the room from room reads (a per-view copy of the
    // scene for the upscaler): that texture's focus views are the room texture's, of its format if it read several.
    if (why && dispatch && (opts.stages & kStageDlss) && nOtherTex == 1 && nRoomRead) {
        const DXGI_FORMAT f = real_desc(otherTex).Format;
        ID3D12Resource* from = roomRead[0];
        for (uint32_t i = 0; i < nRoomRead; ++i)
            if (copy_compatible(roomReadFormat[i], f)) from = roomRead[i];
        note_lineage(otherTex, from, 3);
    }
    if (why) {
        bump(kPostSingle);
        // Its room outputs written on slice 0 only (a draw's: noted after it, note_draw); a single-sample output of a
        // multisampled room read is that room resolved (its lineage).
        s.postWhy = why;
        s.postFrom = msRead ? msRead : lineage_read(s.rtFirst, roomRead, nRoomRead, true);
        for (uint32_t i = 0; i < nRoomUav && dispatch; ++i)
            note_write(
                &s, roomUavs[i], false, s.gamePso, why,
                msRead ? msRead : (roomUavMip[i] ? nullptr : lineage_read(roomUavs[i], roomRead, nRoomRead, false)));
        if (transient >= 0) post.transient[transient].fetch_add(1, std::memory_order_relaxed);
        const bool feeds = output && output == post.finalInput.load(std::memory_order_relaxed);
        if (output && (t.roomSrv || t.roomUav || nRoomRead || feeds))
            note_single(s.gamePso, output, dispatch, why, feeds);
        if (finalPass && t.roomSrv) note_single(s.gamePso, s.finalTarget.resource, false, why);
        return false;
    }
    for (const HandUse& h : hands) {  // (read by the doubled pass: nothing to write after it)
        hand_consumed(h.hand.gameOutput, h.hand.eye);
        bump(kHandsRead);
        if (say(kSayHandBack, 8))
            logf(
                "d3d12 multiview: dlss: focus view %d's upscaled image read in place of the game's output %p by the "
                "pass made again on slice 1 (its own work then applies to it)",
                h.hand.eye, static_cast<void*>(h.hand.gameOutput));
    }
    if (t.atlasOther) {
        post.atlasOther.fetch_add(1, std::memory_order_relaxed);
        note_post(s.gamePso, dispatch,
                  "doubled, but it reads an atlas-size texture outside the room (eye layout at focus coordinates): the "
                  "focus image held while it does",
                  t, groups);
    }
    if (finalPass) {  // (no room output: the focus image is our texture, copied after the draw)
        plan.slot = frameSlot.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < nRoomRead; ++i)
            if (!plan.input || colour_rank(roomReadFormat[i]) > colour_rank(real_desc(plan.input).Format))
                plan.input = roomRead[i];
        if (sceneRoom) plan.input = sceneRoom;  // (the chain off: the check reads the scene colour's slices)
        return true;
    }
    post.doubled.fetch_add(1, std::memory_order_relaxed);
    if (tailPass && plan.tailNode)
        tail_drawn(&plan.tailNode, 1), plan.tail = true;
    else if (tailPass && dispatch)
        tail_drawn(roomUavs, nRoomUav), plan.tail = true;
    else if (tailPass)
        tail_drawn(s.targetRooms, s.targetRoomsN), plan.tail = true;
    for (uint32_t i = 0; i < nRoomUav && dispatch; ++i) note_write(&s, roomUavs[i], true);
    plan.output = output;
    plan.outputMip = outputMip;
    plan.slot = frameSlot.load(std::memory_order_acquire);
    return true;
}

// Ours for a display tail texture outside the room: to the state its doubled pass writes it in, or back.
void tail_ours_barrier(List* l, const PostPlan& plan, bool to) {
    if (!plan.tailOurs) return;
    D3D12_RESOURCE_BARRIER b{};
    const D3D12_RESOURCE_STATES use =
        plan.tailOursUav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition = {plan.tailOurs, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, to ? kTailOursRest : use,
                    to ? use : kTailOursRest};
    barrierOriginal(l, 1, &b);
}
void post_begin(List* l, ListState& s, bool dispatch, const PostPlan& plan) {
    tail_ours_barrier(l, plan, true);
    if (dispatch) {
        for (uint32_t i = 0; i < plan.nSwaps; ++i) computeTableOriginal(l, plan.swaps[i].param, {plan.swaps[i].gpu});
        return;
    }
    if (plan.tailOurs)
        omOriginal(l, 1, &plan.tailOursRtv, FALSE, nullptr);
    else
        omOriginal(l, s.rtN, s.rtSecond, FALSE, nullptr);
    viewportsOriginal(l, 1, &plan.vp);
    scissorsOriginal(l, 1, &plan.sc);
    for (uint32_t i = 0; i < plan.nSwaps; ++i) gfxTableOriginal(l, plan.swaps[i].param, {plan.swaps[i].gpu});
}

void post_end(List* l, ListState& s, bool dispatch, const PostPlan& plan) {
    tail_ours_barrier(l, plan, false);
    if (dispatch) {
        for (uint32_t i = 0; i < plan.nSwaps; ++i)
            computeTableOriginal(l, plan.swaps[i].param, {s.computeTables[plan.swaps[i].param]});
    } else {
        for (uint32_t i = 0; i < plan.nSwaps; ++i)
            gfxTableOriginal(l, plan.swaps[i].param, {s.gfxTables[plan.swaps[i].param]});
        if (plan.tailOurs)
            omOriginal(l, 1, &s.plainRtv, FALSE, nullptr);  // (the game's own target back: it bound no depth)
        else
            omOriginal(l, s.rtN, s.rtBoth, FALSE, s.dsBound ? &s.dsBoth : nullptr);
        if (s.vpN) viewportsOriginal(l, s.vpN, s.vps);
        if (s.scN) {
            scissorsOriginal(l, s.scN, s.scs);
        } else {
            const D3D12_RECT whole{static_cast<LONG>(s.vps[0].TopLeftX), static_cast<LONG>(s.vps[0].TopLeftY),
                                   static_cast<LONG>(s.vps[0].TopLeftX + s.vps[0].Width),
                                   static_cast<LONG>(s.vps[0].TopLeftY + s.vps[0].Height)};
            scissorsOriginal(l, 1, &whole);
        }
    }
    bump(dispatch ? kPostDispatches : kPostDraws);
    if (!plan.output) return;
    // The focus image: slice 1 of the game's final output (last frame's last doubled pass's into a display-referred
    // format: the image the display reads, never an HDR intermediate), as this pass left it.
    Room room;
    if (!room_of(plan.output, &room)) return;
    if (display_referred(room.format)) post.lastOutput.store(plan.output, std::memory_order_relaxed);
    if (!opts.debugImage && plan.output == post.finalSource.load(std::memory_order_relaxed) && room.samples == 1) {
        debug_copy(l, plan.output, room,
                   dispatch ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET, plan.slot);
        bump(kFinalCopies);
    }
}

// ---- the final pass: the draw that writes the image submitted to OpenXR, made again into a texture of ours ----

// The check (opts.check): small copies into a readback buffer of the box edge and a band inside the box from the focus
// image (eye 0's focus view, at its top left) and from the submitted image (eye 0's box), and the same band of the
// tonemap input's two slices when known. Judged by check_frame once the list has run: never a stall. Recorded on the
// final pass's list after it (check_record), or with the focus image the compositor is handed for any other source
// (check_on_image, our own list). Each reason it isn't recorded is logged once (check_skip).
SRWLOCK checkSayLock = SRWLOCK_INIT;
std::unordered_set<const char*> checkSaid;
void check_skip(const char* why) {
    AcquireSRWLockExclusive(&checkSayLock);
    const bool first = checkSaid.size() < 32 && checkSaid.insert(why).second;
    ReleaseSRWLockExclusive(&checkSayLock);
    if (first) logf("d3d12 multiview: check: not recorded: %s", why);
}
struct CheckImage {
    ID3D12Resource* r = nullptr;
    D3D12_RESOURCE_STATES state{};
};
bool check_copies(List* l, const Geometry& g, const SubmittedLayout& lay, CheckImage focus, CheckImage eye,
                  uint64_t eyeImageW, uint32_t eyeImageH, ID3D12Resource* input, D3D12_RESOURCE_STATES inState,
                  std::shared_ptr<Probe>& made, const char*& why) {
    if (!g.focusW || !g.focusH || !g.eyeW) return why = "no focus views drawn yet", false;
    if (!lay.on[0]) return why = "the submitted image's view 0 isn't known", false;
    struct Want {
        ID3D12Resource* r;
        UINT sub;
        D3D12_BOX box;
        int group;
    };
    std::vector<Want> want;
    const UINT fw = g.focusW, fh = g.focusH, b = std::max(2u, fw / 32), bh = std::max(2u, fh / 32);
    auto strips = [&](ID3D12Resource* r, UINT sub, UINT x0, UINT y0, UINT x1, UINT y1, UINT bx, UINT by, int group) {
        if (x1 <= x0 + 2 * bx || y1 <= y0 + 2 * by) return;
        want.push_back({r, sub, {x0, y0, 0, x1, y0 + by, 1}, group});
        want.push_back({r, sub, {x0, y1 - by, 0, x1, y1, 1}, group});
        want.push_back({r, sub, {x0, y0 + by, 0, x0 + bx, y1 - by, 1}, group});
        want.push_back({r, sub, {x1 - bx, y0 + by, 0, x1, y1 - by, 1}, group});
    };
    auto band = [&](ID3D12Resource* r, UINT sub, UINT x0, UINT y0, UINT x1, UINT y1, UINT by, int group) {
        const UINT mid = (y0 + y1) / 2;
        if (x1 > x0 && y1 > y0 + by) want.push_back({r, sub, {x0, mid - by / 2, 0, x1, mid - by / 2 + by, 1}, group});
    };
    strips(focus.r, 0, 0, 0, fw, fh, b, bh, 0);
    band(focus.r, 0, 0, 0, fw, fh, bh, 2);
    // Eye 0's box on the submitted image (its view's rect), and in the atlas (the tonemap input's slice 0); eye 1's box
    // edge too (groups 6, 7: each eye judged on its own data).
    const double bx = g.box, by = g.boxY > 0 ? g.boxY : g.box;
    double cx = g.centre[0][0], cy = g.centre[0][1];
    auto rect = [&](double ox, double oy, double w, double h, UINT maxW, UINT maxH, UINT(&out)[4]) {
        out[0] = static_cast<UINT>(std::clamp(ox + (cx - bx + 1) / 2 * w, 0.0, double(maxW)));
        out[2] = static_cast<UINT>(std::clamp(ox + (cx + bx + 1) / 2 * w, 0.0, double(maxW)));
        out[1] = static_cast<UINT>(std::clamp(oy + (1 - (cy + by)) / 2 * h, 0.0, double(maxH)));
        out[3] = static_cast<UINT>(std::clamp(oy + (1 - (cy - by)) / 2 * h, 0.0, double(maxH)));
    };
    UINT e[4];
    rect(lay.x[0], lay.y[0], lay.w[0], lay.h[0], static_cast<UINT>(eyeImageW), eyeImageH, e);
    const UINT ebx = std::max(1u, b * (e[2] - e[0]) / fw), eby = std::max(1u, bh * (e[3] - e[1]) / fh);
    strips(eye.r, 0, e[0], e[1], e[2], e[3], ebx, eby, 1);
    band(eye.r, 0, e[0], e[1], e[2], e[3], eby, 3);
    if (lay.on[1]) {
        cx = g.centre[1][0];
        cy = g.centre[1][1];
        UINT e1[4];
        rect(lay.x[1], lay.y[1], lay.w[1], lay.h[1], static_cast<UINT>(eyeImageW), eyeImageH, e1);
        strips(focus.r, 0, fw, 0, 2 * fw, fh, b, bh, 6);
        strips(eye.r, 0, e1[0], e1[1], e1[2], e1[3], std::max(1u, b * (e1[2] - e1[0]) / fw),
               std::max(1u, bh * (e1[3] - e1[1]) / fh), 7);
        cx = g.centre[0][0];
        cy = g.centre[0][1];
    }
    // The tonemap input (the room the final pass read): slice 1's band in the focus view, slice 0's in the eye's box.
    Room in{};
    const bool hasInput = input && room_of(input, &in) && in.samples == 1 && !write_state(inState);
    if (hasInput) {
        UINT a[4];
        rect(0, 0, g.eyeW, g.eyeH, g.eyeW, g.eyeH, a);
        band(input, subresource(0, 1, 0, in.mips, 2), 0, 0, fw, fh, bh, 4);
        band(input, 0, a[0], a[1], a[2], a[3], std::max(1u, bh * (a[3] - a[1]) / fh), 5);
    }
    // Their footprints in one buffer (rows 256-aligned, regions 512-aligned).
    std::lock_guard<std::mutex> lock(post.lock);
    if (post.check && frames.load() > post.check->frame + kCheckFrames) {  // (any queue, any source: never stuck)
        if (say(kSayCheckDrop, 16))
            logf(
                "d3d12 multiview: check: the readback recorded at frame %llu not back after %llu frames (queue %d): "
                "dropped, this one recorded",
                static_cast<unsigned long long>(post.check->frame), static_cast<unsigned long long>(kCheckFrames),
                post.check->queue.load());
        post.check.reset();
    }
    if (post.check) return why = "a check already in flight", false;
    post.nRegions = 0;
    uint64_t total = 0;
    float rgb[3];
    const uint8_t zero[16] = {};
    std::vector<const Want*> used;  // (each region's source)
    for (const Want& w : want) {
        if (post.nRegions == std::size(post.regions)) break;
        const DXGI_FORMAT f = real_desc(w.r).Format;
        const uint32_t bpp = texel_rgb(f, zero, rgb);
        if (!bpp) continue;
        used.push_back(&w);
        Post::CheckRegion& c = post.regions[post.nRegions++];
        c.w = w.box.right - w.box.left;
        c.h = w.box.bottom - w.box.top;
        c.pitch = (c.w * bpp + 255) & ~255u;
        c.offset = (total + 511) & ~511ull;
        c.format = f;
        c.group = w.group;
        total = c.offset + static_cast<uint64_t>(c.pitch) * c.h;
    }
    if (!post.nRegions) return why = "no region of a format the check reads", false;
    if (!post.checkBuf || post.checkBufBytes < total) {
        Own own;
        const D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        ComPtr<ID3D12Resource> buf;
        if (FAILED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&buf))))
            return why = "its readback buffer not made", false;
        bury(std::move(post.checkBuf));
        post.checkBuf = buf;
        post.checkBufBytes = total;
    }
    // Sources to COPY_SOURCE and back: the focus image and the submitted image as they rest, the input's two slices.
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    auto move = [&](ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES from) {
        if (from == D3D12_RESOURCE_STATE_COPY_SOURCE) return;
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {r, sub, from, D3D12_RESOURCE_STATE_COPY_SOURCE};
        to.push_back(x);
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        back.push_back(x);
    };
    move(focus.r, 0, focus.state);
    move(eye.r, 0, eye.state);
    if (hasInput) {
        move(input, 0, inState);
        move(input, subresource(0, 1, 0, in.mips, 2), inState);
    }
    if (!to.empty() && !safe_barriers(kSiteProbe, to.data(), to.size()))
        return why = "safe validation refused its barriers", false;
    Own own;
    if (!to.empty()) barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    for (uint32_t i = 0; i < post.nRegions; ++i) {
        const Want& w = *used[i];
        const Post::CheckRegion& c = post.regions[i];
        D3D12_TEXTURE_COPY_LOCATION dst{post.checkBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            src{w.r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.PlacedFootprint = {c.offset, {c.format, c.w, c.h, 1, c.pitch}};
        src.SubresourceIndex = w.sub;
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, &w.box);
    }
    if (!back.empty()) barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    made = std::make_shared<Probe>();
    made->frame = frames.load();
    made->source = post.from.load(std::memory_order_relaxed);
    post.check = made;
    post.checkDue.store(false);
    return true;
}
// On the final pass's list, after it (its texture of ours and the submitted image as render targets).
void check_record(List* l, ListState& s, const PostPlan& plan) {
    if (!post.checkDue.load(std::memory_order_relaxed)) return;
    const char* why = nullptr;
    Geometry g;
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[plan.slot % kFrames];
    ReleaseSRWLockShared(&geometryLock);
    SubmittedLayout lay;
    D3D12_RESOURCE_STATES inState{};
    const bool input = plan.input && (state_in_list(s, plan.input, 0, inState) || closed_state(plan.input, 0, inState));
    std::shared_ptr<Probe> p;
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !plan.ours)
        why = "the final pass on a list that isn't a direct one";
    else if (!submitted_layout(s.finalTarget.resource, lay))
        why = "the final pass's target isn't a submitted image now";
    else if (check_copies(l, g, lay, {plan.ours, D3D12_RESOURCE_STATE_RENDER_TARGET},
                          {s.finalTarget.resource, D3D12_RESOURCE_STATE_RENDER_TARGET}, s.finalTarget.w,
                          s.finalTarget.h, input ? plan.input : nullptr, inState, p, why)) {
        // (no ExecuteCommandLists hook: no submission seen, read kRingFrames frames on, as the slice probe is)
        if (!opts.executeHook) {
            p->value.store(p->frame + 1);
            p->queue.store(0);
        }
        s.probes.push_back(p);
        return;
    }
    if (why) check_skip(why);
}
// The image the final pass last wrote (a submitted image): the eye the check compares any focus image source against.
void note_final_target(const PlainRtv& target) {
    std::lock_guard<std::mutex> lock(post.finalLock);
    post.checkEye = target;
}
// With the focus image the compositor is handed (any source but the final pass, whose check rides its own list): on our
// list, before it closes; stamped with our fence on our queue.
void check_on_image(List* l, ID3D12Resource* image, const Geometry& g, std::shared_ptr<Probe>& out) {
    out.reset();
    if (!opts.check || !post.checkDue.load(std::memory_order_relaxed)) return;
    PlainRtv eye;
    {
        std::lock_guard<std::mutex> lock(post.finalLock);
        eye = post.checkEye;
    }
    SubmittedLayout lay;
    const char* why = nullptr;
    if (!eye.resource)
        why = "no final pass seen (the submitted image it would be compared with is unknown)";
    else if (!submitted_layout(eye.resource, lay))
        why = "the image the final pass last wrote isn't a submitted image now";
    else if (check_copies(l, g, lay, {image, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE},
                          {eye.resource, D3D12_RESOURCE_STATE_RENDER_TARGET}, eye.w, eye.h, nullptr, {}, out, why))
        return;
    if (why) check_skip(why);
}

void note_final(ID3D12PipelineState* pso, uint32_t roomSrv, const PlainRtv& target, const char* why) {
    const uint64_t key = reinterpret_cast<uint64_t>(pso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(why) ^ 0x5a5a;
    AcquireSRWLockExclusive(&post.sayLock);
    const bool first = post.said.size() < 256 && post.said.insert(key).second;
    ReleaseSRWLockExclusive(&post.sayLock);
    if (!first) return;
    std::pair<uint64_t, uint64_t> h{};
    AcquireSRWLockShared(&vsHashLock);
    if (const auto it = vsHashes.find(pso); it != vsHashes.end()) h = it->second;
    ReleaseSRWLockShared(&vsHashLock);
    logf(
        "d3d12 multiview: post: final pass %p %016llx %016llx reading %u room SRV(s) into a non-room target %p "
        "%llux%u fmt %d (a submitted swap chain image): %s%s",
        static_cast<void*>(pso), static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second),
        roomSrv, static_cast<void*>(target.resource), static_cast<unsigned long long>(target.w), target.h,
        static_cast<int>(target.format), why ? "kept single: " : "doubled into our focus image", why ? why : "");
}

// Our texture for the final pass (made again when the target's format family changes or the atlas does), its RTV in
// the game's view format. False with why (the memory guard, a creation refused).
bool final_texture(const Geometry& g, const PlainRtv& target, PostPlan& plan, const char*& why) {
    DXGI_FORMAT oursFormat, copyFormat;
    final_formats(target.format, oursFormat, copyFormat);
    std::lock_guard<std::mutex> lock(post.finalLock);
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                2ull * g.eyeW,
                                g.eyeH,
                                1,
                                1,
                                oursFormat,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    if (!post.finalTex || post.finalMade.Width != d.Width || post.finalMade.Height != d.Height ||
        post.finalMade.Format != d.Format) {
        Own own;
        ComPtr<ID3D12Resource> made;
        if (!post.finalRtvHeap) {
            const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
            if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&post.finalRtvHeap)))) {
                why = "our RTV heap not made";
                return false;
            }
        }
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        if (!vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramFinal)) {
            why = "our texture left out (the video memory guard)";
            return false;
        }
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   nullptr, IID_PPV_ARGS(&made)))) {
            why = "our texture not made (CreateCommittedResource failed)";
            return false;
        }
        bury(std::move(post.finalTex));  // (lists recorded before may still draw into it)
        post.finalTex = made;
        post.finalMade = d;
        post.finalView = DXGI_FORMAT_UNKNOWN;
        logf("d3d12 multiview: post: final pass: our texture %llux%u fmt %d made (the game's target %p %llux%u fmt %d)",
             static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
             static_cast<void*>(target.resource), static_cast<unsigned long long>(target.w), target.h,
             static_cast<int>(target.format));
    }
    if (post.finalView != target.format) {  // (an RTV is read when it's bound: rewriting it leaves recorded lists be)
        D3D12_RENDER_TARGET_VIEW_DESC v{};
        v.Format = target.format;
        v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        rtvOriginal(device.Get(), post.finalTex.Get(), &v, post.finalRtvHeap->GetCPUDescriptorHandleForHeapStart());
        post.finalView = target.format;
        post.finalCopy = copyFormat;
    }
    if (plan.sc.right > static_cast<LONG>(d.Width) || plan.sc.bottom > static_cast<LONG>(d.Height)) {
        why = "the focus views don't fit our texture";  // (safe validation: never a draw past ours)
        return false;
    }
    plan.ours = post.finalTex.Get();
    plan.oursRtv = post.finalRtvHeap->GetCPUDescriptorHandleForHeapStart();
    return true;
}

void final_begin(List* l, const PostPlan& plan) {
    omOriginal(l, 1, &plan.oursRtv, FALSE, nullptr);
    viewportsOriginal(l, 1, &plan.vp);
    scissorsOriginal(l, 1, &plan.sc);
    for (uint32_t i = 0; i < plan.nSwaps; ++i) gfxTableOriginal(l, plan.swaps[i].param, {plan.swaps[i].gpu});
}

// The game's tables, target, viewport and scissor back; our texture's focus views copied into the focus image.
void final_end(List* l, ListState& s, const PostPlan& plan) {
    for (uint32_t i = 0; i < plan.nSwaps; ++i)
        gfxTableOriginal(l, plan.swaps[i].param, {s.gfxTables[plan.swaps[i].param]});
    omOriginal(l, 1, &s.finalRtv, FALSE, nullptr);
    if (s.vpN) viewportsOriginal(l, s.vpN, s.vps);
    if (s.scN) {
        scissorsOriginal(l, s.scN, s.scs);
    } else {
        const D3D12_RECT whole{static_cast<LONG>(s.vps[0].TopLeftX), static_cast<LONG>(s.vps[0].TopLeftY),
                               static_cast<LONG>(s.vps[0].TopLeftX + s.vps[0].Width),
                               static_cast<LONG>(s.vps[0].TopLeftY + s.vps[0].Height)};
        scissorsOriginal(l, 1, &whole);
    }
    bump(kPostDraws);
    post.finalPasses.fetch_add(1, std::memory_order_relaxed);
    DXGI_FORMAT copyFormat;
    {
        std::lock_guard<std::mutex> lock(post.finalLock);
        copyFormat = post.finalCopy;
    }
    if (opts.check) check_record(l, s, plan);
    final_publish(l, plan, s.finalTarget.resource, copyFormat);
}
// Our texture's focus views into the focus image (final_end, and focus_aa's deferred redraw).
// `again`: the deferred list's copy over one the game's list already made this frame (not counted twice).
void final_publish(List* l, const PostPlan& plan, ID3D12Resource* finalTarget, DXGI_FORMAT copyFormat, bool again) {
    if (opts.debugImage) return;  // (the debug source's copies make the image then)
    if (post_fallback()) {        // (seen: the post source is back from the next frame on)
        post.finalThis.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const Room ours{copyFormat, 1, 1, 0};
    const uint64_t before = debug.copies.load();
    debug_copy(l, plan.ours, ours, D3D12_RESOURCE_STATE_RENDER_TARGET, plan.slot, 0);
    if (debug.copies.load() == before || again) return;  // (refused: logged by the validation)
    bump(kFinalCopies);
    post.finalThis.fetch_add(1, std::memory_order_relaxed);
    post.finalImage.store(finalTarget, std::memory_order_relaxed);
}

// ---- focus_aa's deferred redraw ----
//
// With focus_aa's triggers on, the final pass isn't drawn again in the game's list: what our redraw needs is captured
// there (the game's pipeline, root signature and every root argument by its parameter's type, heaps, input
// assembler, draw; our texture, its viewport and the tables plan.swaps remade, whose ring slots live until the
// queue's fence after the game's submission) with the textures it reads. Right after the game's whole
// ExecuteCommandLists that holds that list (aa_deferred), one list of ours on that queue runs the focus AA queued for
// it, hands back into slice 1, draws the final pass again into our texture and copies the focus image: everything
// the game wrote is finished, nothing of its batch split, every state the explicit barriers of the submitted lists
// left (the queue's book; book_refusal's rules).
struct FinalCapture {
    const void* gameList = nullptr;  // (identity only)
    uint64_t gen = 0;                // the list's recording it was made in (ListState::recordGen)
    uint64_t frame = 0;
    bool submitted = false;
    size_t writesMark = 0;            // the list's writes before the final pass (ListState::allWrites)
    ComPtr<ID3D12PipelineState> pso;  // (held until our deferred list's fence passed: see DeferredRing::held)
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const RootShape> shape;
    ID3D12DescriptorHeap* heaps[2] = {};
    ComPtr<ID3D12DescriptorHeap> heapRefs[2];
    UINT heapN = 0;
    float blend[4] = {1, 1, 1, 1};
    UINT stencilRef = 0;
    UINT viewMask = 0;
    bool viewMaskSet = false;
    D3D12_SHADING_RATE shadingRate = D3D12_SHADING_RATE_1X1;
    D3D12_SHADING_RATE_COMBINER combiners[2] = {};
    bool shadingRateSet = false;
    UINT64 tables[64] = {}, cbv[64] = {}, srv[64] = {}, uav[64] = {};
    UINT64 gameTables[64] = {};    // (the game's own, before our slice-1 swaps: its reads looked up again at submit)
    std::vector<uint32_t> consts;  // 64 x 64
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_VERTEX_BUFFER_VIEW vbs[16] = {};
    uint32_t vbMask = 0;
    D3D12_INDEX_BUFFER_VIEW ib{};
    bool hasIb = false;
    ListState::DrawArgs draw;
    PostPlan plan;
    ID3D12Resource* finalTarget = nullptr;
    std::vector<ID3D12Resource*> reads;  // the textures its tables read (rooms through slice-1 views)
    std::vector<ComPtr<ID3D12Resource>> readRefs;  // (held, as the pipeline)
    std::vector<uint32_t> readWhere;               // each read's root parameter << 16 | slot in its table
    ComPtr<ID3D12Resource> sceneRef;               // our scene copy it reads (plan.sceneTex), held
    // A display tail's pass (the chain off, final_tail): drawn again before the final pass in our deferred list into
    // its target rooms' slice 1; the final pass's capture holds them, in recording order.
    D3D12_CPU_DESCRIPTOR_HANDLE tailRtvs[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    UINT tailRtN = 0;
    std::vector<ID3D12Resource*> tailTargets;
    std::vector<ComPtr<ID3D12Resource>> tailTargetRefs;
    ComPtr<ID3D12Resource> tailOurs;  // (a tail pass into a texture outside the room: ours, drawn into at rest state)
    std::vector<FinalCapture> tail;
};
// A texture the final pass reads, for a refusal line: where it is bound, what it is, how it was made.
std::string describe_read(ID3D12Resource* r, uint32_t where) {
    const D3D12_RESOURCE_DESC d = real_desc(r);
    char name[96] = {};
    {
        wchar_t w[64] = {};
        UINT size = sizeof(w) - sizeof(wchar_t);
        Own own;
        if (SUCCEEDED(r->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, w)))
            WideCharToMultiByte(CP_UTF8, 0, w, -1, name, sizeof(name) - 1, nullptr, nullptr);
    }
    Created c;
    bool enhanced = false;
    const bool seen = created_of(r, c, enhanced);
    char made[64];
    if (seen)
        std::snprintf(made, sizeof(made), "in state 0x%x%s", c.state, c.simultaneous ? " (simultaneous access)" : "");
    else
        std::snprintf(made, sizeof(made), "where the core didn't see it");
    char t[360];
    std::snprintf(t, sizeof(t),
                  "texture %p (root parameter %u slot %u) %llux%u x%u fmt %d mips %u flags 0x%x, name '%s', made %s%s",
                  static_cast<void*>(r), where >> 16, where & 0xFFFF, static_cast<unsigned long long>(d.Width),
                  d.Height, d.DepthOrArraySize, static_cast<int>(d.Format), d.MipLevels, static_cast<unsigned>(d.Flags),
                  name, made, enhanced ? ", named by an enhanced barrier" : "");
    return t;
}
std::vector<FinalCapture> aaFinals;  // under aaJobLock
std::vector<FinalCapture> aaTails;   // under aaJobLock: display tail passes until their final pass takes them
const char* aa_fill_capture(List* l, ListState& s, const std::shared_ptr<const RootShape>& shape, const PostPlan& plan,
                            FinalCapture& c);
// A list reset before its capture was submitted: the capture goes (its ring slots go with the list's).
// (captures are destroyed after aaJobLock is let go: their last reference may free a room texture, whose release
// drops the jobs that use it under that lock)
void aa_drop_finals(const void* list) {
    std::vector<FinalCapture> gone;
    {
        std::lock_guard<std::mutex> lock(aaJobLock);
        for (auto it = aaFinals.begin(); it != aaFinals.end();)
            if (it->gameList == list && !it->submitted) {
                aa_count("a final pass capture dropped: its list was reset before it was submitted");
                gone.push_back(std::move(*it));
                it = aaFinals.erase(it);
            } else {
                ++it;
            }
    }
}
// The work already submitted for the frame whose capture was refused: never redrawn, dropped now.
void aa_drop_submitted_jobs() {
    if (!aaJobCount.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaJobs.begin(); it != aaJobs.end();)
        if (it->submitted) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("focus work dropped: the final pass capture it was for was refused");
            it = aaJobs.erase(it);
        } else {
            ++it;
        }
    aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
}
std::mutex aaRootSaidLock;
std::vector<const void*> aaRootSaid;  // root signatures whose shape was logged (once each)

// The textures the tables at `tables` read, as their descriptors are recorded now (null), or why they can't be listed.
const char* aa_table_reads(const RootShape& shape, const UINT64 (&tables)[64], std::vector<ID3D12Resource*>& reads,
                           std::vector<uint32_t>* where = nullptr) {
    for (UINT i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& ts = shape.params[i];
        if (!ts.table || ts.sampler || !tables[i]) continue;
        if (ts.unbounded) return "an unbounded descriptor table (its reads can't be listed)";
        UINT base = 0;
        const std::shared_ptr<HeapRec> heap = heap_at_gpu(tables[i], base);
        for (uint32_t k = 0; k < ts.count; ++k) {
            if (!(ts.used >> k & 1)) continue;
            ViewRec rec;
            if (!heap || base + k >= heap->count || !rec_of(heap->ids[base + k].load(std::memory_order_relaxed), rec))
                return "a descriptor of its tables not recorded (its resource not known)";
            if (rec.kind == 2) return "it writes a UAV";
            if (rec.kind == 1 && rec.resource && rec.dim != D3D12_RESOURCE_DIMENSION_BUFFER &&
                std::find(reads.begin(), reads.end(), rec.resource) == reads.end()) {
                reads.push_back(rec.resource);
                if (where) where->push_back(i << 16 | k);  // (root parameter, slot in its table)
            }
        }
    }
    return nullptr;
}
const char* aa_capture_refusal(const ListState& s, const RootShape& shape, std::vector<ID3D12Resource*>& reads,
                               std::vector<uint32_t>* where) {
    for (UINT i = 0; i < shape.params.size() && i < 64; ++i) {
        const TableShape& ts = shape.params[i];
        if (ts.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && ts.constants &&
            (ts.constants > 64 || (s.gfxConstSet[i] & (ts.constants >= 64 ? ~0ull : (1ull << ts.constants) - 1)) !=
                                      (ts.constants >= 64 ? ~0ull : (1ull << ts.constants) - 1)))
            return "a root constants parameter not all set (or past 64 values)";
        if (ts.type == D3D12_ROOT_PARAMETER_TYPE_UAV && s.gfxUav[i]) return "a root UAV (it may write anything)";
    }
    return aa_table_reads(shape, s.gfxTables, reads, where);
}

bool aa_capture_final(List* l, ListState& s, const PostPlan& plan) {
    const auto refuse = [&](const char* why) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        aa_count(why);
        aa_drop_jobs(l);
        aa_drop_submitted_jobs();
        aa_shown(false, false);
        if (say(kSayFocusAaCapture, 8))
            logf(
                "d3d12 multiview: focus aa: the final pass not deferred (%s): its redraw in the game's list stands, no "
                "focus AA this frame",
                why);
        return false;
    };
    if (prof::phase_no_deferred(s.profPhase)) return refuse("the GPU profile's phase without focus AA");
    if (s.renderPass) return refuse("inside a render pass");
    if (!s.gfxRoot || !s.gamePso || !plan.ours) return refuse("its pipeline or root signature not known");
    const std::shared_ptr<const RootShape> shape = shape_of(s.gfxRoot);
    if (!shape) return refuse("its root signature's shape not known");
    {  // (once per root signature: its parameters, so a run tells which kinds the final pass binds)
        std::lock_guard<std::mutex> lock(aaRootSaidLock);
        if (std::find(aaRootSaid.begin(), aaRootSaid.end(), s.gfxRoot) == aaRootSaid.end() && aaRootSaid.size() < 16) {
            aaRootSaid.push_back(s.gfxRoot);
            std::string t;
            for (UINT i = 0; i < shape->params.size(); ++i) {
                const TableShape& ts = shape->params[i];
                char one[80];
                std::snprintf(one, sizeof(one), "%s%u:%s", t.empty() ? "" : " ", i,
                              ts.type == 0   ? (ts.sampler     ? "samplers"
                                                : ts.unbounded ? "table(unbounded)"
                                                               : "table")
                              : ts.type == 1 ? "constants"
                              : ts.type == 2 ? "CBV"
                              : ts.type == 3 ? "SRV"
                                             : "UAV");
                t += one;
                if (ts.type == 1) t += "(" + std::to_string(ts.constants) + ")";
                if (ts.type == 0 && !ts.sampler && !ts.unbounded) t += "(" + std::to_string(ts.count) + ")";
            }
            logf(
                "d3d12 multiview: focus aa: final pass root signature %p: %zu parameter(s): %s; topology %d, vertex "
                "buffers 0x%x, index buffer %s",
                static_cast<void*>(s.gfxRoot), shape->params.size(), t.c_str(), static_cast<int>(s.topology), s.vbMask,
                s.hasIb ? "yes" : "no");
        }
    }
    FinalCapture c;
    if (const char* why = aa_fill_capture(l, s, shape, plan, c)) return refuse(why);
    c.finalTarget = s.finalTarget.resource;
    // (its display tail's passes recorded before it in this list this frame: drawn again before it, the focus AA into
    // the scene copy the first of them reads; none or a part: the final pass alone, no focus AA)
    if (plan.tailLive) {
        std::vector<FinalCapture> parts;
        {
            std::lock_guard<std::mutex> lock(aaJobLock);
            for (auto it = aaTails.begin(); it != aaTails.end();)
                if (it->gameList == l && it->gen == s.recordGen && it->frame == c.frame) {
                    parts.push_back(std::move(*it));
                    it = aaTails.erase(it);
                } else {
                    ++it;
                }
        }
        size_t covered = 0;
        ID3D12Resource* scene = nullptr;
        {
            std::lock_guard<std::mutex> lock(post.tailLock);
            for (const void* r : post.tailRooms)
                covered += std::any_of(parts.begin(), parts.end(),
                                       [&](const FinalCapture& p) {
                                           return std::find(p.tailTargets.begin(), p.tailTargets.end(), r) !=
                                                  p.tailTargets.end();
                                       })
                               ? 1
                               : 0;
            covered = covered == post.tailRooms.size() ? covered : 0;
        }
        for (const FinalCapture& p : parts)
            if (p.plan.sceneTex) scene = p.plan.sceneTex;
        if (covered && scene) {
            c.tail = std::move(parts);
            c.plan.sceneTex = scene;
            c.sceneRef = scene;
        } else {
            aa_count("a display tail not captured whole in the final pass's list (its passes drawn once, no focus AA)");
        }
    }
    std::vector<FinalCapture> gone;  // (destroyed after the lock: see aa_drop_finals)
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaFinals.begin(); it != aaFinals.end();)  // (one per list; never submitted within 8 frames: gone)
        if ((it->gameList == l && !it->submitted) || it->frame + 8 < c.frame) {
            gone.push_back(std::move(*it));
            it = aaFinals.erase(it);
        } else {
            ++it;
        }
    aaFinals.push_back(std::move(c));
    return true;
}
// A display tail's pass made again in the game's list (plan.tail), captured for the final pass's (aa_capture_final).
std::atomic<bool> deferredTailOff{false};  // (the tests' control: no display tail in the deferred list)
void aa_capture_tail(List* l, ListState& s, const PostPlan& plan) {
    if (deferredTailOff.load(std::memory_order_relaxed)) return;
    const std::shared_ptr<const RootShape> shape = s.gfxRoot ? shape_of(s.gfxRoot) : nullptr;
    FinalCapture c;
    if (prof::phase_no_deferred(s.profPhase))
        return aa_count("a display tail pass not captured (the GPU profile's phase)");
    if (!shape || !s.gamePso || s.renderPass) return aa_count("a display tail pass not captured (no state to draw it)");
    if (const char* why = aa_fill_capture(l, s, shape, plan, c)) return aa_count(why);
    if (plan.tailOurs) {  // (its target the game's texture outside the room: ours drawn into)
        c.tailRtN = 1;
        c.tailRtvs[0] = plan.tailOursRtv;
        c.tailTargets.push_back(plan.tailNode);
        c.tailTargetRefs.emplace_back(plan.tailNode);
        c.tailOurs = plan.tailOurs;
    } else {
        c.tailRtN = s.rtN;
        std::memcpy(c.tailRtvs, s.rtSecond, sizeof(c.tailRtvs[0]) * s.rtN);
        for (uint32_t i = 0; i < s.targetRoomsN; ++i) {
            c.tailTargets.push_back(s.targetRooms[i]);
            c.tailTargetRefs.emplace_back(s.targetRooms[i]);
        }
    }
    std::vector<FinalCapture> gone;
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (auto it = aaTails.begin(); it != aaTails.end();)
        if (it->frame + 8 < c.frame || (it->gameList == l && it->gen != s.recordGen)) {
            gone.push_back(std::move(*it));
            it = aaTails.erase(it);
        } else {
            ++it;
        }
    if (aaTails.size() < 64) aaTails.push_back(std::move(c));
}
// The draw state focus_aa's deferred list draws a pass again with (the final pass, a display tail's), or why not.
const char* aa_fill_capture(List* l, ListState& s, const std::shared_ptr<const RootShape>& shape, const PostPlan& plan,
                            FinalCapture& c) {
    if (const char* why = aa_capture_refusal(s, *shape, c.reads, &c.readWhere)) return why;
    if (s.topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) return "its primitive topology not seen";
    if (s.predicated) return "it is predicated";
    if (s.shadingRateImage) return "a shading rate image is bound";
    if (s.roomWritesFull) return "its list's room writes overflowed";
    if (s.allWritesFull) return "its list's writes overflowed (later writes can't be checked)";
    c.gameList = l;
    c.gen = s.recordGen;
    c.frame = frames.load(std::memory_order_relaxed) + 1;
    c.writesMark = s.allWrites.size();
    c.pso = s.gamePso;
    c.root = s.gfxRoot;
    c.shape = shape;
    c.heapN = s.heapN;
    c.heaps[0] = s.heaps[0], c.heaps[1] = s.heaps[1];
    c.heapRefs[0] = s.heaps[0], c.heapRefs[1] = s.heaps[1];
    for (ID3D12Resource* rr : c.reads) c.readRefs.emplace_back(rr);
    std::memcpy(c.blend, s.blend, sizeof(c.blend));
    c.stencilRef = s.stencilRef;
    c.viewMask = s.viewMask, c.viewMaskSet = s.viewMaskSet;
    c.shadingRate = s.shadingRate, c.shadingRateSet = s.shadingRateSet;
    c.combiners[0] = s.combiners[0], c.combiners[1] = s.combiners[1];
    std::memcpy(c.tables, s.gfxTables, sizeof(c.tables));
    std::memcpy(c.gameTables, s.gfxTables, sizeof(c.gameTables));
    for (uint32_t i = 0; i < plan.nSwaps; ++i) c.tables[plan.swaps[i].param] = plan.swaps[i].gpu;
    std::memcpy(c.cbv, s.gfxCbv, sizeof(c.cbv));
    std::memcpy(c.srv, s.gfxSrv, sizeof(c.srv));
    std::memcpy(c.uav, s.gfxUav, sizeof(c.uav));
    if (s.gfxConsts) c.consts.assign(s.gfxConsts.get(), s.gfxConsts.get() + 64 * 64);
    c.topology = s.topology;
    std::memcpy(c.vbs, s.vbs, sizeof(c.vbs));
    c.vbMask = s.vbMask;
    c.ib = s.ib;
    c.hasIb = s.hasIb;
    c.draw = s.lastDraw;
    c.plan = plan;
    c.sceneRef = plan.sceneTex;
    return nullptr;
}

// A copy or resolve of a room texture into a submitted swap chain image (the game's last write a copy, e.g. after an
// MSAA resolve or an upscaler's output): its slice 1's focus views are the focus image.
void final_from_copy(List* l, ID3D12Resource* dst, ID3D12Resource* src, D3D12_RESOURCE_STATES srcState,
                     const char* what) {
    Room room;
    SubmittedLayout lay;
    if (!(opts.stages & kStagePost) || !is_active() || opts.debugImage || !room_of(src, &room) ||
        !submitted_layout(dst, lay))
        return;
    Geometry g;
    if (!geometry_now(g)) return;
    // (the chain off: only the scene colour's slice 1 is drawn; another room's is the eye's steps the focus skipped)
    if (!opts.postChain && src != post.sceneRoom.load(std::memory_order_relaxed)) {
        if (say(kSayFinal, 8))
            logf(
                "d3d12 multiview: post: final pass: a %s of room %p (fmt %d) into the submitted image: not the scene "
                "colour (post chain off: its slice 1 isn't drawn): no focus image from it",
                what, static_cast<void*>(src), static_cast<int>(room.format));
        return;
    }
    if (post_fallback()) {  // (seen: the post source is back from the next frame on)
        post.finalThis.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t before = debug.copies.load();
    debug_copy(l, src, room, srcState, frameSlot.load(std::memory_order_acquire));
    if (debug.copies.load() == before) return;
    bump(kFinalCopies);
    post.finalThis.fetch_add(1, std::memory_order_relaxed);
    post.finalImage.store(dst, std::memory_order_relaxed);
    if (say(kSayFinal, 8))
        logf(
            "d3d12 multiview: post: final pass: a %s of room %p (fmt %d) into the submitted image %p: its slice 1 is "
            "the focus image",
            what, static_cast<void*>(src), static_cast<int>(room.format), static_cast<void*>(dst));
}

// Stage 3: each room texture's subresource states as the lists closed last left them (a list that doesn't move one
// itself starts it in the state an earlier one left: focus_source's carried state).
SRWLOCK closedLock = SRWLOCK_INIT;
// Each entry: the state an explicit barrier of `list` left (this list's barriers are all we record: a promotion isn't
// one), and whether that list has been submitted since it closed, on which queue (executeHook: note_submitted).
struct ClosedState {
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    const void* list = nullptr;  // (identity only)
    bool submitted = false;
    const void* queue = nullptr;
};
std::map<std::pair<ID3D12Resource*, UINT>, ClosedState> closedStates;
std::unordered_map<const void*, const void*> listQueue;  // a list -> the queue it was last submitted on (closedLock)
// Each queue's book of the room textures' states its submitted lists left (StateBook; under closedLock), and the book
// our deferred list is recorded against (aa_deferred: focus_source and hand_back_as read it for that list).
std::unordered_map<const void*, StateBook> queueBooks;
std::unordered_map<const void*, const void*> roomLastQueue;  // a room -> the queue of the list that moved it last
std::atomic<uint64_t> aaSubmitSeq{0};
std::unordered_map<const void*, uint64_t>
    roomWriteSeq;  // a room -> the last submission whose list wrote it (closedLock)
thread_local const StateBook* submitBook = nullptr;
thread_local const void* submitQueue = nullptr;  // (aa_deferred: the queue our list goes on)
thread_local const std::unordered_map<const void*, const void*>* submitLastQueue = nullptr;
// A room's state from the book our spliced list is recorded against, when book_refusal takes it (`why` otherwise).
bool book_state(ID3D12Resource* r, uint32_t sub, D3D12_RESOURCE_STATES& out, const char*& why) {
    uint32_t v = 0;
    const bool found = submitBook && submitBook->get(r, sub, v);
    bool other = false;
    if (submitLastQueue)
        if (const auto it = submitLastQueue->find(r); it != submitLastQueue->end()) other = it->second != submitQueue;
    const bool simultaneous = (real_desc(r).Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
    // No followed list on any queue ever moved it: its initial state, when that is exact (initial_state_refusal).
    if (!found && submitLastQueue && !submitLastQueue->count(r)) {
        Created c;
        bool enhanced = false;
        const bool seen = created_of(r, c, enhanced);
        const uint64_t unfollowed = aaUnfollowedSeq.load(std::memory_order_relaxed);
        if (const char* no = initial_state_refusal(seen, c.state, c.simultaneous || simultaneous, enhanced,
                                                   seen && unfollowed > c.seq)) {
            why = no;
            return false;
        }
        why = nullptr;
        out = static_cast<D3D12_RESOURCE_STATES>(c.state);
        return true;
    }
    why = book_refusal((opts.stages & kStagePost) != 0, found, v, simultaneous, other);
    if (why) return false;
    out = static_cast<D3D12_RESOURCE_STATES>(v);
    return true;
}
thread_local const void* spliceGameList = nullptr;  // (aa_deferred: the game's list the final pass was in)
void forget_stage(ID3D12Resource* room);
// A resource made: no state an older one at its address left in focus_aa's books (only while its triggers run).
extern std::atomic<uint64_t> aaDeferredTicks, aaBookTicks;
void forget_book_entry(const void* r) {
    if (!aa_auto()) return;
    AcquireSRWLockExclusive(&closedLock);
    for (auto& [q, book] : queueBooks) book.forget(r);
    roomLastQueue.erase(r);
    roomWriteSeq.erase(r);
    ReleaseSRWLockExclusive(&closedLock);
}
void forget_closed(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&closedLock);
    closedStates.erase(closedStates.lower_bound({r, 0}), closedStates.upper_bound({r, UINT_MAX}));
    for (auto& [q, book] : queueBooks) book.forget(r);
    roomLastQueue.erase(r);
    roomWriteSeq.erase(r);
    ReleaseSRWLockExclusive(&closedLock);
    aa_forget_jobs(r);  // (work queued with it: dropped, never run on a freed room)
    forget_stage(r);
}
void note_closed(List* l, const ListState& s) {
    if (s.states.empty()) return;
    std::vector<std::pair<std::pair<ID3D12Resource*, UINT>, D3D12_RESOURCE_STATES>> rooms1;
    for (const auto& e : s.states)
        if (room_of(e.first.first)) rooms1.push_back(e);
    if (rooms1.empty()) return;
    AcquireSRWLockExclusive(&closedLock);
    for (const auto& [key, state] : rooms1) {
        if (key.second == UINT_MAX)
            closedStates.erase(closedStates.lower_bound({key.first, 0}),
                               closedStates.upper_bound({key.first, UINT_MAX}));
        closedStates[key] = {state, l, false, nullptr};
    }
    ReleaseSRWLockExclusive(&closedLock);
}
// ExecuteCommandLists of the game's (before it runs): each list's closed states submitted, on `q`; the queue each list
// last ran on (the one a list recorded again will most likely run on).
void note_submitted_body(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);
void note_submitted(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    // (only for focus_aa's own triggers: no cost to a session without them)
    if (!aa_auto() || !(opts.stages & kStagePost)) return;
    const int64_t t0 = ticks();
    note_submitted_body(q, n, cmds);
    const uint64_t t = static_cast<uint64_t>(ticks() - t0);
    aaDeferredTicks.fetch_add(t, std::memory_order_relaxed);
    aaBookTicks.fetch_add(t, std::memory_order_relaxed);
}
void note_submitted_body(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    // Each list's state read in place (not copied): the submitting thread owns its lists for this call, so none is
    // reset while it runs; ListState objects live as long as their list.
    std::vector<const ListState*> st(n, nullptr);
    std::vector<uint64_t> gens(n, 0);
    AcquireSRWLockShared(&listLock);
    for (UINT i = 0; i < n; ++i)  // (each list's explicit end states, in submission order; the rooms it wrote)
        if (const auto it = lists.find(reinterpret_cast<List*>(cmds[i])); it != lists.end() && it->second) {
            st[i] = it->second.get();
            gens[i] = it->second->recordGen;
        }
    ReleaseSRWLockShared(&listLock);
    std::vector<uint64_t> seqs(n);
    for (UINT i = 0; i < n; ++i) {
        seqs[i] = aaSubmitSeq.fetch_add(1, std::memory_order_relaxed) + 1;
        if (!st[i]) aaUnfollowedSeq.store(seqs[i], std::memory_order_relaxed);
    }
    aaSubmitSeqNow.store(seqs.empty() ? 0 : seqs.back(), std::memory_order_relaxed);
    {  // focus_aa's work queued in these lists: submitted, with the rooms each list wrote after its trigger
        std::lock_guard<std::mutex> lock(aaJobLock);
        for (AaJob& j : aaJobs)
            for (UINT i = 0; i < n; ++i)
                if (!j.submitted && st[i] && j.gameList == cmds[i] && gens[i] == j.gen) {
                    j.submitted = true;
                    j.submitSeq = seqs[i];
                    const std::vector<ID3D12Resource*>& w = st[i]->roomWrites;
                    if (j.writeMark < w.size()) {
                        j.writtenAfter.assign(w.begin() + static_cast<std::ptrdiff_t>(j.writeMark), w.end());
                        const auto& info = st[i]->roomWriteInfo;
                        if (j.writeMark < info.size())
                            j.writtenAfterInfo.assign(info.begin() + static_cast<std::ptrdiff_t>(j.writeMark),
                                                      info.end());
                    }
                }
        for (FinalCapture& f : aaFinals)
            for (UINT i = 0; i < n; ++i)
                if (f.gameList == cmds[i] && gens[i] == f.gen) f.submitted = true;
    }
    AcquireSRWLockExclusive(&closedLock);
    StateBook& book = queueBooks[q];
    for (UINT i = 0; i < n; ++i) {
        listQueue[cmds[i]] = q;
        if (!st[i]) {  // (a list whose barriers we didn't follow may have moved any room: the book starts over)
            book.s.clear();
            continue;
        }
        book.apply(st[i]->states);
        const void* prev = nullptr;
        for (const auto& e : st[i]->states)
            if (e.first.first != prev) roomLastQueue[prev = e.first.first] = q;
        for (ID3D12Resource* w : st[i]->roomWrites) roomWriteSeq[w] = seqs[i];
    }
    ReleaseSRWLockExclusive(&closedLock);
}
bool closed_state(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out) {
    AcquireSRWLockShared(&closedLock);
    bool found = false;
    if (const auto it = closedStates.find({r, sub}); it != closedStates.end())
        out = it->second.state, found = true;
    else if (const auto all = closedStates.find({r, UINT_MAX}); all != closedStates.end())
        out = all->second.state, found = true;
    ReleaseSRWLockShared(&closedLock);
    return found;
}
// As closed_state, and whether that state is exact for `ours` (the list we record into): `why` null when it is
// (d3d12_multiview_logic.h carried_state_refusal), else why not.
bool closed_state_exact(ID3D12Resource* r, UINT sub, const void* ours, D3D12_RESOURCE_STATES& out, const char*& why) {
    CarriedRecord rec;
    rec.explicitBarrier = true;  // (only barriers are recorded)
    const D3D12_RESOURCE_DESC d = real_desc(r);
    rec.buffer = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    rec.simultaneous = (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
    const void* ourQueue = nullptr;
    AcquireSRWLockShared(&closedLock);
    const ClosedState* c = nullptr;
    if (const auto it = closedStates.find({r, sub}); it != closedStates.end())
        c = &it->second;
    else if (const auto all = closedStates.find({r, UINT_MAX}); all != closedStates.end())
        c = &all->second;
    if (c) out = c->state, rec.submitted = c->submitted, rec.queue = c->queue;
    if (const auto q = listQueue.find(ours); q != listQueue.end()) ourQueue = q->second;
    ReleaseSRWLockShared(&closedLock);
    why = c ? carried_state_refusal(rec, ourQueue) : "no closed list left it a state";
    return c != nullptr;
}

HRESULT STDMETHODCALLTYPE closeHook(List* l) {
    if (!ownCalls) aa_close(l);  // (an eye still armed with no draw after its trigger: declined, never run here)
    HookClock clock(kHookLists);
    if (!ownCalls) {
        ListState& s = state_of(l);
        finish_pass(l, s);
        flush_writes(s);
        if (opts.stages & (kStageDlss | kStagePost)) note_closed(l, s);  // (stage 1: a slice fill's source state)
        s.eiBatch.open = false;
        arg_ring_close(l, s);
        prof_list_close(l, s);
    }
    return closeOriginal(l);
}

// The game's submissions: lists that hold heap-tail slots or slice probes of ours get our fence's next value on that
// queue, signalled right after them (their slots come free once the GPU is past it).
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
ExecuteFn executeOriginal;
std::atomic<bool> ringByFramesSaid{false};
// Each list's slots are stamped (and marked submitted) before the lists go to the queue: a list the game resets on
// another thread as soon as ExecuteCommandLists returns can then neither give back slots still in flight nor race
// with us on them. Our fence's value is taken first and signalled right after the game's lists, under one lock.
void stamp_lists(const std::vector<ListState*>& ours, int qi, uint64_t value) {
    for (ListState* s : ours) {
        s->submitted = true;  // (its slots are never given back at its reset: stamped, or held for good)
        if (qi < 0) continue;
        const uint64_t stamp = DescriptorRing::stamp_of(static_cast<uint32_t>(qi), value);
        for (const ListState::RingUse& u : s->ringUses) {
            std::lock_guard<std::mutex> lock(u.heap->ringLock);
            u.heap->ring.submit(u.at, u.n, stamp);
        }
        for (const std::shared_ptr<Probe>& p : s->probes) {
            p->value.store(value, std::memory_order_release);
            p->queue.store(qi, std::memory_order_release);
        }
    }
}
// focus_aa's deferred list: one list of ours per queue (a ring of allocators, our fence), recorded and submitted
// right after the game's ExecuteCommandLists that holds a captured final pass (aa_deferred).
struct DeferredRing {
    static constexpr uint32_t kSlots = 8;
    std::mutex lock;
    ID3D12Device* device = nullptr;  // (identity: the device its objects were made on)
    ComPtr<ID3D12CommandAllocator> alloc[kSlots];
    uint64_t value[kSlots] = {};
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t counter = 0, next = 0;
    bool failed = false;
    // The captures each slot's list drew from (pipeline, root signature, heaps, textures): released when the slot is
    // used again, its fence passed (outside the ring's lock: a release may free a room texture).
    std::vector<FinalCapture> held[kSlots];
};
// By queue; another device behind the same address (a new session) gets a new ring, the old one freed once its fence
// passed its last list. No fixed number of queues.
std::unordered_map<const void*, std::shared_ptr<DeferredRing>> deferredRings;
std::vector<std::shared_ptr<DeferredRing>> deferredGraveyard;  // (under deferredRingsLock)
std::mutex deferredRingsLock;
std::shared_ptr<DeferredRing> deferred_ring(ID3D12CommandQueue* q) {
    ComPtr<ID3D12Device> d;
    {
        Own own;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&d)))) return nullptr;
    }
    std::lock_guard<std::mutex> lock(deferredRingsLock);
    std::shared_ptr<DeferredRing>& slot = deferredRings[q];
    if (slot && slot->device == d.Get()) return slot->failed ? nullptr : slot;
    for (auto it = deferredGraveyard.begin(); it != deferredGraveyard.end();)
        it = !(*it)->fence || (*it)->fence->GetCompletedValue() >= (*it)->counter ? deferredGraveyard.erase(it)
                                                                                  : std::next(it);
    if (slot) deferredGraveyard.push_back(std::move(slot));
    auto r = std::make_shared<DeferredRing>();
    r->device = d.Get();
    const D3D12_COMMAND_LIST_TYPE type = q->GetDesc().Type;
    Own own;
    bool ok = type == D3D12_COMMAND_LIST_TYPE_DIRECT &&
              SUCCEEDED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&r->fence)));
    for (uint32_t i = 0; ok && i < DeferredRing::kSlots; ++i)
        ok = SUCCEEDED(d->CreateCommandAllocator(type, IID_PPV_ARGS(&r->alloc[i])));
    ok = ok && SUCCEEDED(d->CreateCommandList(0, type, r->alloc[0].Get(), nullptr, IID_PPV_ARGS(&r->list))) &&
         SUCCEEDED(r->list->Close());
    r->failed = !ok;
    logf("d3d12 multiview: focus aa: our deferred lists on queue %p %s", static_cast<const void*>(q),
         ok ? "made (focus AA and the final pass drawn again right after the game's submission)"
            : "NOT made (not a direct queue, or refused): the final pass drawn again in the game's list instead");
    slot = r;
    return ok ? r : nullptr;
}
// The captures our deferred lists drew from, let go as soon as each list's fence passed (`wait`: the tests, after
// waiting for the last one), so the game's textures are freed about when it releases them. Destroyed outside every
// lock (a release may free a room texture, whose release takes the jobs' lock).
void release_held(bool wait) {
    std::vector<std::shared_ptr<DeferredRing>> rings;
    {
        std::lock_guard<std::mutex> lock(deferredRingsLock);
        for (auto& [q, ring] : deferredRings) rings.push_back(ring);
    }
    std::vector<FinalCapture> gone;
    for (const std::shared_ptr<DeferredRing>& ring : rings) {
        if (!ring || !ring->fence) continue;
        if (wait && ring->fence->GetCompletedValue() < ring->counter)
            ring->fence->SetEventOnCompletion(ring->counter, nullptr);
        std::lock_guard<std::mutex> lock(ring->lock);
        const uint64_t done = ring->fence->GetCompletedValue();
        for (uint32_t k = 0; k < DeferredRing::kSlots; ++k)
            if (!ring->held[k].empty() && done >= ring->value[k]) {
                for (FinalCapture& f : ring->held[k]) gone.push_back(std::move(f));
                ring->held[k].clear();
            }
    }
}
// The deferred list's last submission: debug_image waits for it on the session's queue when it went on another.
std::mutex deferredLastLock;
ComPtr<ID3D12Fence> deferredLastFence;  // (under deferredLastLock)
ID3D12CommandQueue* deferredLastQueue = nullptr;
uint64_t deferredLastValue = 0;
uint64_t deferredLastFrame = 0;  // frames when it was submitted (the frame frame() closes next)
std::atomic<uint64_t> deferredImageMatched{0}, deferredImageWaits{0};  // (the tests) debug_image saw this frame's
ID3D12Device* deferredLastDevice = nullptr;  // (identity: no wait across devices)

// A texture our redraw reads: its state for every subresource the same in the book (book_state's rules), else why.
bool deferred_read_state(ID3D12Resource* r, D3D12_RESOURCE_STATES& out, const char*& why) {
    const D3D12_RESOURCE_DESC d = real_desc(r);
    const uint32_t subs = static_cast<uint32_t>(d.MipLevels ? d.MipLevels : 1) *
                          (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : d.DepthOrArraySize);
    if (subs > 64) return why = "a texture it reads has over 64 subresources", false;
    for (uint32_t i = 0; i < subs; ++i) {
        D3D12_RESOURCE_STATES st{};
        if (!book_state(r, i, st, why)) return false;
        if (i && st != out) return why = "a texture it reads isn't in one state across its subresources", false;
        out = st;
    }
    return true;
}

// Once per room (up to 8): what wrote a room focus_aa's work uses after its trigger, in the trigger's list and in
// later submissions, so a run tells what the focus AA's input holds at the end of the submission.
void say_written_after(const AaJob& j, const std::unordered_map<const void*, uint64_t>& seqOf) {
    static std::mutex lock;
    static std::vector<const void*> named;
    const ID3D12Resource* const used[4] = {j.in[0], j.in[1], j.in[2], j.target};
    const char* const role[4] = {"colour", "depth", "motion", "hand-back target"};
    for (int u = 0; u < 4; ++u) {
        if (!used[u]) continue;
        uint32_t writes = 0, intoSlice1 = 0;
        std::string writers;
        int listed = 0;
        for (size_t i = 0; i < j.writtenAfter.size(); ++i) {
            if (j.writtenAfter[i] != used[u]) continue;
            const ListState::RoomWriteInfo w =
                i < j.writtenAfterInfo.size() ? j.writtenAfterInfo[i] : ListState::RoomWriteInfo{};
            writes += w.n;
            if (w.both) intoSlice1 += w.n;
            if (listed < 4) {
                char t[200];
                if (w.writer) {
                    std::pair<uint64_t, uint64_t> h{};
                    AcquireSRWLockShared(&vsHashLock);
                    if (const auto it = vsHashes.find(static_cast<ID3D12PipelineState*>(const_cast<void*>(w.writer)));
                        it != vsHashes.end())
                        h = it->second;
                    ReleaseSRWLockShared(&vsHashLock);
                    std::snprintf(t, sizeof(t), "%sa draw by pipeline %p (vs %016llx ps %016llx) x%u (%s)",
                                  listed ? ", " : "", w.writer, static_cast<unsigned long long>(h.first),
                                  static_cast<unsigned long long>(h.second), w.n,
                                  w.both ? "both slices" : "slice 0 only");
                } else
                    std::snprintf(t, sizeof(t), "%s%s x%u (%s)", listed ? ", " : "", w.why ? w.why : "a copy or clear",
                                  w.n, w.both ? "both slices" : "slice 0 only");
                writers += t;
                ++listed;
            }
        }
        const auto seq = seqOf.find(used[u]);
        const bool later = seq != seqOf.end() && seq->second > j.submitSeq;
        if (!writes && !later) continue;
        {
            std::lock_guard<std::mutex> hold(lock);
            if (named.size() >= 8 || std::find(named.begin(), named.end(), used[u]) != named.end()) continue;
            named.push_back(used[u]);
        }
        const D3D12_RESOURCE_DESC d = real_desc(const_cast<ID3D12Resource*>(used[u]));
        logf(
            "d3d12 multiview: focus aa: deferred: eye %d's %s room %p (%llux%u fmt %d) written after its trigger: %u "
            "write(s) in the trigger's list after it, %u into slice 1 (what the focus AA reads)%s%s; %s; the focus "
            "AA takes its contents at the end of the submission",
            j.eye, role[u], static_cast<const void*>(used[u]), static_cast<unsigned long long>(d.Width), d.Height,
            static_cast<int>(d.Format), writes, intoSlice1, writes ? ": " : "", writers.c_str(),
            later ? "a later submission wrote it too" : "no later submission wrote it");
    }
}
// (the check's second half, in our deferred list: both centre texels to the readback, the game's from the book's state)
void depth_check_compare(ID3D12Resource* gameDepth) {
    std::lock_guard<std::mutex> lock(depthCheck.lock);
    if (depthCheck.stage != 1 || !deferredRecording) return;
    Geometry g;
    if (!geometry_now(g) || !g.eyeW) return;
    D3D12_RESOURCE_STATES st{};
    const char* why = "";
    if (!book_state(gameDepth, 0, st, why)) return;
    ID3D12GraphicsCommandList* l = deferredRecording;
    const D3D12_BOX centre{g.eyeW / 2, g.eyeH / 2, 0, g.eyeW / 2 + 1, g.eyeH / 2 + 1, 1};
    ID3D12Resource* src[2] = {depthCheck.eye.Get(), gameDepth};
    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Transition = {src[0], 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[1].Transition = {gameDepth, 0, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
    const UINT nb = st == D3D12_RESOURCE_STATE_COPY_SOURCE ? 1 : 2;
    Own own;
    barrierOriginal(l, nb, b);
    for (int i = 0; i < 2; ++i) {
        D3D12_TEXTURE_COPY_LOCATION to{depthCheck.readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            from{src[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        to.PlacedFootprint = {static_cast<UINT64>(i) * 512, {real_desc(src[i]).Format, 1, 1, 1, 256}};
        if (i == 1) to.PlacedFootprint.Footprint.Format = aa_typed(real_desc(gameDepth).Format);
        copyRegionOriginal(l, &to, 0, 0, 0, &from, &centre);
    }
    for (UINT i = 0; i < nb; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    barrierOriginal(l, nb, b);
    depthCheck.gameDepth = gameDepth;
    depthCheck.frame = frames.load();
    depthCheck.stage = 2;
}
// Camera motion for the focus views (the game's packing pass found): where our vectors copy is zero, the position
// rebuilt from our depth copy with the packing pass's inverse rows of the eye's constant buffer (read by its GPU
// address: this frame's, still valid right after the game's submission) and projected with its current and previous
// rows; k x (current - previous) NDC written in the vectors' own convention. Each focus texel's eye NDC from the drawn
// slot geometry's box. One dispatch for both eyes (the eye's buffer by its pixel offset row: the lower x the left).
constexpr char kCameraMotionCs[] = R"(
cbuffer K : register(b0) { float2 eyeSize; uint2 focusSize; uint4 rects; float4 origins; float2 density;
                           float2 factor; uint4 rowsAt; uint yNeg; uint3 pad; };
cbuffer PA : register(b1) { float4 ra[32]; };
cbuffer PB : register(b2) { float4 rb[32]; };
Texture2D<float> depthT : register(t0);
RWTexture2D<float2> vec : register(u0);
RWByteAddressBuffer count : register(u1);
float4 row(bool a, uint i) { return a ? ra[i] : rb[i]; }
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= 2 * focusSize.x || id.y >= focusSize.y) return;
    const uint eye = id.x >= focusSize.x ? 1 : 0;
    const uint2 local = uint2(id.x - eye * focusSize.x, id.y);
    const uint2 px = uint2((eye ? rects.z : rects.x) + local.x, (eye ? rects.w : rects.y) + local.y);
    const float2 v = vec[px];
    if (v.x != 0 || v.y != 0) return;
    const float pa = ra[rowsAt.w].x, pb = rb[rowsAt.w].x;
    if (pa == pb) return;  // (the two dispatches' eyes can't be told apart: nothing written)
    const bool useA = (eye == 0) == (pa < pb);
    const float2 ep = (eye ? origins.zw : origins.xy) + (float2(local) + 0.5) / density;
    const float2 uv = ep / eyeSize;
    const float4 n = float4(uv.x * 2 - 1, yNeg ? 1 - uv.y * 2 : uv.y * 2 - 1, depthT[px], 1);
    float4 P = 0;
    [unroll] for (uint k = 0; k < 4; ++k) P += row(useA, rowsAt.x + k) * n[k];
    const float4 w = float4(P.xyz / P.w, 1);
    float4 c = 0, q = 0;
    [unroll] for (uint j = 0; j < 4; ++j) {
        c += row(useA, rowsAt.y + j) * w[j];
        q += row(useA, rowsAt.z + j) * w[j];
    }
    vec[px] = (c.xy / c.w - q.xy / q.w) * factor;
    count.InterlockedAdd(0, 1);
})";
struct CameraGpu {
    ID3D12Device* device = nullptr;
    bool tried = false, ready = false;
    std::string why;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;  // 8 slots x 3 (depth SRV, vectors UAV, counter UAV)
    UINT step = 0, slot = 0;
    ComPtr<ID3D12Resource> counter, zero, readback;  // (a count of the texels filled, read back once)
    int counted = 0;  // 0 not yet, 1 copied to the readback (frame in countFrame), 2 logged
    uint64_t countFrame = 0;
    dxil::CameraMotionEncoding enc;
    const void* pso0 = nullptr;
} cam;
std::mutex camLock;
bool camera_setup(ID3D12Device* d) {
    if (cam.device != d) cam = {}, cam.device = d;
    if (cam.ready) return true;
    if (cam.tried) return false;
    cam.tried = true;
    Own own;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{DXGI_FORMAT_R16G16_FLOAT};
    if (FAILED(d->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
        !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
        return cam.why = "this GPU can't read RG16F through a UAV", false;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kCameraMotionCs, sizeof(kCameraMotionCs) - 1, "mv12_camera_motion", nullptr, nullptr, "main",
                          "cs_5_0", 0, 0, &code, &errors)))
        return cam.why = "its shader didn't compile", false;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0}};
    D3D12_ROOT_PARAMETER p[5] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 28};
    p[1].ParameterType = p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].Descriptor = {1, 0};
    p[2].Descriptor = {2, 0};
    p[3].ParameterType = p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[3].DescriptorTable = {1, &ranges[0]};
    p[4].DescriptorTable = {1, &ranges[1]};
    const D3D12_ROOT_SIGNATURE_DESC rd{5, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(d, 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&cam.root))))
        return cam.why = "its root signature", false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = cam.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 24,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           256,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&cam.pso))) ||
        FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cam.heap))) ||
        FAILED(d->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&cam.counter))))
        return cam.why = "its pipeline, heap or counter", false;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(d->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&cam.zero))) ||
        FAILED(d->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&cam.readback))))
        return cam.why = "its buffers", false;
    void* z = nullptr;
    if (SUCCEEDED(cam.zero->Map(0, nullptr, &z))) {
        std::memset(z, 0, 256);
        cam.zero->Unmap(0, nullptr);
    }
    cam.step = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    cam.ready = true;
    return true;
}
const char* camera_motion(ID3D12GraphicsCommandList* l, const FinalCapture& f,
                          std::vector<ComPtr<ID3D12Resource>>& keep) {
    PackingCapture pc;
    {
        std::lock_guard<std::mutex> lock(packingCapture.lock);
        pc.frame = packingCapture.frame, pc.pso = packingCapture.pso, pc.n = packingCapture.n;
        pc.va[0] = packingCapture.va[0], pc.va[1] = packingCapture.va[1];
    }
    const uint64_t now = frames.load(std::memory_order_relaxed);
    if (!pc.n || pc.frame + 1 < now)
        return "deferred: the packing pass's dispatches not seen this frame (no camera motion)";
    if (pc.n != 2) return "deferred: the packing pass dispatched other than once per eye this frame (no camera motion)";
    const std::shared_ptr<const PackingPass> pp = packing_of(pc.pso);
    if (!pp) return "deferred: the packing pass's pipeline no longer known";
    RoleCopy d, v;
    {
        std::lock_guard<std::mutex> lock(roleLock);
        d = roleCopy[1];
        v = roleCopy[2];
    }
    if (!d.tex || !v.tex) return "deferred: our depth or vectors copy not made";
    ComPtr<ID3D12Device> dev;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) return "deferred: our list's device not answered";
    std::lock_guard<std::mutex> lock(camLock);
    if (!camera_setup(dev.Get())) {
        if (say(kSayFocusAaCamera, 4)) logf("d3d12 multiview: focus aa: camera motion off: %s", cam.why.c_str());
        return "deferred: camera motion off (its line says why)";
    }
    Geometry g;
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[f.plan.slot % kFrames];
    ReleaseSRWLockShared(&geometryLock);
    if (!g.eyeW || !g.focusW) return "deferred: no geometry in the final pass's slot";
    uint32_t rect[2][4];
    float density[2];
    focus_rects(g, rect, density);
    const FocusPlace p0 = focus_place(g, 0), p1 = focus_place(g, 1);
    const dxil::CameraMotionEncoding& e = pp->enc;
    uint32_t k[28] = {};
    auto fl = [](float x) {
        uint32_t u;
        std::memcpy(&u, &x, 4);
        return u;
    };
    k[0] = fl(static_cast<float>(g.eyeW)), k[1] = fl(static_cast<float>(g.eyeH));
    k[2] = g.focusW, k[3] = g.focusH;
    k[4] = rect[0][0], k[5] = rect[0][1], k[6] = rect[1][0], k[7] = rect[1][1];
    k[8] = fl(p0.origin[0]), k[9] = fl(p0.origin[1]), k[10] = fl(p1.origin[0]), k[11] = fl(p1.origin[1]);
    k[12] = fl(density[0]), k[13] = fl(density[1]);
    k[14] = fl(e.factor[0]), k[15] = fl(e.factor[1]);
    k[16] = static_cast<uint32_t>(e.inverse), k[17] = static_cast<uint32_t>(e.current);
    k[18] = static_cast<uint32_t>(e.previous), k[19] = static_cast<uint32_t>(e.pixelOffsetRow);
    k[20] = e.yNegated ? 1 : 0;
    const UINT base = (cam.slot++ % 8) * 3;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = cam.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = cam.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * cam.step;
    gpu.ptr += static_cast<UINT64>(base) * cam.step;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = aa_typed(d.tex->GetDesc().Format);
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(d.tex.Get(), &sv, cpu);
    D3D12_CPU_DESCRIPTOR_HANDLE c1 = cpu, c2 = cpu;
    c1.ptr += cam.step;
    c2.ptr += 2ull * cam.step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = v.tex->GetDesc().Format;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev->CreateUnorderedAccessView(v.tex.Get(), nullptr, &uv, c1);
    D3D12_UNORDERED_ACCESS_VIEW_DESC cv{};
    cv.Format = DXGI_FORMAT_R32_TYPELESS;
    cv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    cv.Buffer = {0, 64, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
    dev->CreateUnorderedAccessView(cam.counter.Get(), nullptr, &cv, c2);
    D3D12_GPU_DESCRIPTOR_HANDLE g1 = gpu;
    g1.ptr += cam.step;
    Own own;
    l->CopyBufferRegion(cam.counter.Get(), 0, cam.zero.Get(), 0, 4);
    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Transition = {v.tex.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    b[1].Transition = {cam.counter.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    barrierOriginal(l, 2, b);
    ID3D12DescriptorHeap* heaps[] = {cam.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(cam.root.Get());
    l->SetPipelineState(cam.pso.Get());
    l->SetComputeRoot32BitConstants(0, 28, k, 0);
    l->SetComputeRootConstantBufferView(1, pc.va[0]);
    l->SetComputeRootConstantBufferView(2, pc.va[1]);
    l->SetComputeRootDescriptorTable(3, gpu);
    l->SetComputeRootDescriptorTable(4, g1);
    l->Dispatch((2 * g.focusW + 7) / 8, (g.focusH + 7) / 8, 1);
    b[0].Transition = {v.tex.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSceneRest};
    b[1].Transition = {cam.counter.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    barrierOriginal(l, 2, b);
    if (cam.counted == 0) {
        l->CopyBufferRegion(cam.readback.Get(), 0, cam.counter.Get(), 0, 4);
        cam.counted = 1;
        cam.countFrame = now;
        cam.enc = e;
        cam.pso0 = pc.pso;
    }
    b[1].Transition = {cam.counter.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    barrierOriginal(l, 1, &b[1]);
    keep.push_back(d.tex);
    keep.push_back(v.tex);
    return nullptr;
}
void camera_log() {  // (once a second: the first count read back, a few frames after its copy)
    std::lock_guard<std::mutex> lock(camLock);
    if (cam.counted != 1 || frames.load() < cam.countFrame + 4 || !cam.readback) return;
    uint32_t n = 0;
    void* q = nullptr;
    if (SUCCEEDED(cam.readback->Map(0, nullptr, &q))) {
        std::memcpy(&n, q, 4);
        cam.readback->Unmap(0, nullptr);
    }
    logf(
        "d3d12 multiview: focus aa: camera motion from the game's packing pass %p (rows %d-%d inverse, %d-%d current, "
        "%d-%d previous): %u focus texels/frame filled",
        cam.pso0, cam.enc.inverse, cam.enc.inverse + 3, cam.enc.current, cam.enc.current + 3, cam.enc.previous,
        cam.enc.previous + 3, n);
    cam.counted = 2;
}
// "Ours in, ours out" for a deferred job (the chain off): colour our scene copy, depth and vectors our copies made at
// the end of the stereo passes that drew them this frame, the result into our scene copy; the vectors' scale from the
// encoding of the pipeline that drew them. Null, or why not.
const char* deferred_ours(const AaJob& j, const FinalCapture& f, FocusAaInputs& a,
                          std::vector<ComPtr<ID3D12Resource>>& keep) {
    RoleCopy d, v;
    {
        std::lock_guard<std::mutex> lock(roleLock);
        d = roleCopy[1];
        v = roleCopy[2];
    }
    const uint64_t now = frames.load(std::memory_order_relaxed);
    if (!d.tex || d.frame + 1 < now)
        return "deferred: our depth copy not made this frame (no stereo pass into the scene colour with a depth target "
               "ended since)";
    if (d.room != j.in[1]) {
        static std::atomic<const void*> saidDepth{nullptr};
        if (saidDepth.exchange(j.in[1]) != j.in[1])
            logf(
                "d3d12 multiview: focus aa: depth from the scene's depth target %p (fmt %d), not the depth texture the "
                "game hands its upscaler (room %p, fmt %d, %u mips: made from it by a pass kept single, its slice 1 "
                "not drawn)",
                static_cast<void*>(d.room), static_cast<int>(real_desc(d.room).Format), static_cast<void*>(j.in[1]),
                static_cast<int>(real_desc(j.in[1]).Format), real_desc(j.in[1]).MipLevels);
        if (log_debug()) depth_check_compare(j.in[1]);
    }
    if (!v.tex || v.room != j.in[2] || v.frame + 1 < now)
        return "deferred: our vectors copy not made this frame (no stereo pass into its room ended since)";
    Velocity enc;
    if (!velocity_of(v.writer, enc))
        return "deferred: the vectors' pipeline has no motion-vector encoding the core recognises (its line says why)";
    Geometry g;
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[f.plan.slot % kFrames];
    ReleaseSRWLockShared(&geometryLock);
    if (!g.eyeW || !g.eyeH) return "deferred: no geometry in the final pass's slot";
    a.ours[0] = f.plan.sceneTex, a.ours[1] = d.tex.Get(), a.ours[2] = v.tex.Get();
    a.oursOut = f.plan.sceneTex;
    a.oursState = kSceneRest;
    a.geometrySlot = static_cast<int>(f.plan.slot);
    a.motionScale[0] = enc.perNdc[0] * static_cast<float>(g.eyeW);
    a.motionScale[1] = enc.perNdc[1] * static_cast<float>(g.eyeH);
    keep.push_back(d.tex);  // (held until our list's fence passed, as the capture)
    keep.push_back(v.tex);
    return nullptr;
}
// The game's exposure (the mod's trigger named it) copied into a 1x1 of ours in our deferred list, from the state the
// queue's book holds (the never-moved rule too); not exact: none (the mod's upscaler then declines: no guessed one).
ComPtr<ID3D12Resource> aaExposure[2];
void deferred_exposure(ID3D12GraphicsCommandList* l, const AaJob& j, FocusAaInputs& a) {
    a.exposureWanted = true;
    a.exposure = nullptr;
    D3D12_RESOURCE_STATES st{};
    const char* why = "";
    if (!book_state(j.exposure, 0, st, why)) {
        if (say(kSayFocusAaExposure, 4))
            logf("d3d12 multiview: focus aa: deferred: the game's exposure not copied: %s: %s", why,
                 describe_read(j.exposure, UINT32_MAX).c_str());
        return;
    }
    const D3D12_RESOURCE_DESC ed = real_desc(j.exposure);
    ComPtr<ID3D12Resource>& ours = aaExposure[j.eye & 1];
    if (!ours || ours->GetDesc().Format != ed.Format || ours->GetDesc().Width != ed.Width ||
        ours->GetDesc().Height != ed.Height) {
        D3D12_RESOURCE_DESC d = ed;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        d.MipLevels = 1;
        d.DepthOrArraySize = 1;
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        Own own;
        ComPtr<ID3D12Resource> made;
        if (ed.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSceneRest, nullptr,
                                                   IID_PPV_ARGS(&made))))
            return;
        bury(std::move(ours));
        ours = made;
    }
    D3D12_RESOURCE_BARRIER b[2] = {};
    UINT nb = 0;
    if (st != D3D12_RESOURCE_STATE_COPY_SOURCE)
        b[nb++].Transition = {j.exposure, 0, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
    b[nb++].Transition = {ours.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_COPY_DEST};
    D3D12_TEXTURE_COPY_LOCATION to{ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        from{j.exposure, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    {
        Own own;
        barrierOriginal(l, nb, b);
        copyRegionOriginal(l, &to, 0, 0, 0, &from, nullptr);
        for (UINT i = 0; i < nb; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        barrierOriginal(l, nb, b);
    }
    a.exposure = ours.Get();
    static std::atomic<bool> told{false};
    if (!told.exchange(true))
        logf(
            "d3d12 multiview: focus aa: deferred: the game's exposure %p (state 0x%x, from the queue's book) copied "
            "into ours for the mod's upscaler",
            static_cast<void*>(j.exposure), static_cast<unsigned>(st));
}
std::atomic<uint64_t> aaDeferredTicks{0};  // our time on the submitting thread (the book, our list, NGX)
std::atomic<uint64_t> aaBookTicks{0};      // ... of it, the book and the checks before anything is recorded
uint64_t aaDeferredTicksNow() {
    return aaDeferredTicks.load(std::memory_order_relaxed);
}
uint64_t aaBookTicksNow() {
    return aaBookTicks.load(std::memory_order_relaxed);
}
void aa_deferred_body(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);
void aa_deferred(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    if (!aa_auto()) return;
    const int64_t t0 = ticks();
    aa_deferred_body(q, n, cmds);
    aaDeferredTicks.fetch_add(static_cast<uint64_t>(ticks() - t0), std::memory_order_relaxed);
}
thread_local int64_t aaBookStart = 0;  // (aa_deferred_body: when it began; the book's share ends at recording)
void aa_book_done() {
    if (aaBookStart) aaBookTicks.fetch_add(static_cast<uint64_t>(ticks() - aaBookStart), std::memory_order_relaxed);
    aaBookStart = 0;
}
void aa_deferred_body(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    aaBookStart = ticks();
    struct BookAtExit {
        ~BookAtExit() { aa_book_done(); }
    } bookAtExit;
    std::vector<FinalCapture> finals;
    std::vector<AaJob> mine;
    {
        std::lock_guard<std::mutex> lock(aaJobLock);
        for (auto it = aaFinals.begin(); it != aaFinals.end();)
            if (it->submitted && std::find(cmds, cmds + n, it->gameList) != cmds + n) {
                finals.push_back(std::move(*it));
                it = aaFinals.erase(it);
            } else {
                ++it;
            }
        if (finals.empty()) return;
        for (auto it = aaJobs.begin(); it != aaJobs.end();)  // (the work its lists queued, submitted by now)
            if (it->submitted) {
                mine.push_back(std::move(*it));
                it = aaJobs.erase(it);
            } else {
                ++it;
            }
        aaJobCount.store(static_cast<uint32_t>(aaJobs.size()), std::memory_order_relaxed);
    }
    for (size_t i = 0; i + 1 < finals.size(); ++i)
        aa_count("a final pass captured again before ours ran (the later one drawn)");
    const FinalCapture& f = finals.back();
    struct Shown {  // (each final pass counted once: per eye, its focus view AA'd or plain)
        bool aa[2] = {};
        ~Shown() { aa_shown(aa[0], aa[1]); }
    } shown;
    {  // A descriptor range the game rewrote between recording and submission (legal in a volatile range: read at
        // execution) would leave our barriers on the textures it used to name: its reads listed again now.
        bool same = true;
        auto sameReads = [&](const FinalCapture& c) {
            std::vector<ID3D12Resource*> now;
            const char* why = c.shape ? aa_table_reads(*c.shape, c.gameTables, now) : "no shape";
            bool ok = !why && now.size() == c.reads.size();
            for (size_t i = 0; ok && i < now.size(); ++i)
                ok = std::find(c.reads.begin(), c.reads.end(), now[i]) != c.reads.end();
            return ok;
        };
        same = sameReads(f);
        for (const FinalCapture& t : f.tail) same = same && sameReads(t);
        if (!same) {
            aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
            aaSpliceDropped.fetch_add(mine.size(), std::memory_order_relaxed);
            aa_count("deferred: a descriptor the final pass reads was rewritten after it was recorded");
            for (size_t i = 0; i < mine.size(); ++i) aa_count("deferred: its final pass's descriptors were rewritten");
            if (say(kSayFocusAaDeferred, 8))
                log_line(
                    "d3d12 multiview: focus aa: deferred: the final pass's descriptors were rewritten after it was "
                    "recorded (a volatile range): not drawn again, its redraw in the game's list stands");
            return;
        }
    }
    // (a capture from frames ago: its ring slots and the game's descriptors may have moved on)
    if (f.frame + 2 < frames.load(std::memory_order_relaxed) + 1) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        aaSpliceDropped.fetch_add(mine.size(), std::memory_order_relaxed);
        for (size_t i = 0; i < mine.size(); ++i) aa_count("deferred: its final pass capture is frames old");
        return;
    }
    // What the game wrote after the final pass in this submission (its own list after it, the lists after that one):
    // a texture the final pass reads among them would be read as written later.
    std::vector<ID3D12Resource*> later;
    // (the submission's lists, for a read-only texture read as it is: read_as_is_refusal; the submitting thread owns
    // them for this call)
    std::vector<const ListState*> submission;
    bool allFollowed = true;
    AcquireSRWLockShared(&listLock);
    bool after = false, laterFull = false;
    for (UINT i = 0; i < n; ++i) {
        const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
        allFollowed = allFollowed && it != lists.end() && it->second;
        if (it == lists.end() || !it->second) continue;
        submission.push_back(it->second.get());
        const std::vector<ID3D12Resource*>& w = it->second->allWrites;
        if ((cmds[i] == f.gameList || after) && it->second->allWritesFull) laterFull = true;
        if (cmds[i] == f.gameList) {
            after = true;
            if (f.writesMark < w.size())
                later.insert(later.end(), w.begin() + static_cast<std::ptrdiff_t>(f.writesMark), w.end());
        } else if (after) {
            later.insert(later.end(), w.begin(), w.end());
        }
    }
    ReleaseSRWLockShared(&listLock);
    const auto dropJobs = [&](const char* why) {
        aaSpliceDropped.fetch_add(mine.size(), std::memory_order_relaxed);
        for (size_t i = 0; i < mine.size(); ++i) aa_count(why);
    };
    const std::shared_ptr<DeferredRing> r = deferred_ring(q);
    if (!r) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        return dropJobs("deferred: no list of ours for that queue (the focus views keep the drawn scene)");
    }
    std::vector<FinalCapture> released;  // (destroyed after the ring's lock below is let go)
    std::lock_guard<std::mutex> ringLock(r->lock);
    const uint32_t slot = static_cast<uint32_t>(r->next % DeferredRing::kSlots);
    if (r->fence->GetCompletedValue() < r->value[slot]) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        return dropJobs("deferred: our lists' ring is busy");
    }
    released.swap(r->held[slot]);
    // The queue's book after the game's whole submission, which queue moved each resource last, and which
    // submission wrote each room last.
    // (only the entries of the textures this frame's work touches: the whole book is every texture the game moves)
    StateBook book;
    std::unordered_map<const void*, const void*> lastQueue;
    std::unordered_map<const void*, uint64_t> seqOf;
    // (the final pass's reads, then its display tail's reads and targets: each moved to a read state below)
    std::vector<ID3D12Resource*> reads = f.reads;
    std::vector<uint32_t> readWhere = f.readWhere;
    for (const FinalCapture& t : f.tail) {
        for (ID3D12Resource* x : t.reads)
            if (std::find(reads.begin(), reads.end(), x) == reads.end()) reads.push_back(x);
        for (ID3D12Resource* x : t.tailTargets)
            if (std::find(reads.begin(), reads.end(), x) == reads.end()) reads.push_back(x);
    }
    std::vector<const void*> need(reads.begin(), reads.end());
    for (const AaJob& j : mine) need.insert(need.end(), {j.in[0], j.in[1], j.in[2], j.target, j.exposure});
    AcquireSRWLockShared(&closedLock);
    const auto bookIt = queueBooks.find(q);
    for (const void* res : need) {
        if (!res) continue;
        if (bookIt != queueBooks.end())
            if (const auto e = bookIt->second.s.find(res); e != bookIt->second.s.end()) book.s[res] = e->second;
        if (const auto it = roomLastQueue.find(res); it != roomLastQueue.end()) lastQueue[res] = it->second;
        if (const auto it = roomWriteSeq.find(res); it != roomWriteSeq.end()) seqOf[res] = it->second;
    }
    ReleaseSRWLockShared(&closedLock);
    submitBook = &book;
    submitQueue = q;
    submitLastQueue = &lastQueue;
    // The final pass's reads first: a frame whose redraw can't be exact runs none of its focus AA (the game list's
    // redraw stands). Each read from the state the book holds (a read state as it is; any other moved there and back).
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    const char* why = laterFull ? "a list after it wrote more textures than are tracked" : nullptr;
    size_t whyAt = SIZE_MAX, at = 0;  // (the read it is about)
    for (ID3D12Resource* res : reads) {
        if (why) break;
        whyAt = at++;
        if (std::find(later.begin(), later.end(), res) != later.end()) {
            why = "a texture it reads is written again later in the game's submission";
            break;
        }
        D3D12_RESOURCE_STATES st{};
        const char* w = "";
        if (!deferred_read_state(res, st, w)) {
            // (a read-only texture the game's pass read here with no barrier: read as it is, no barrier of ours)
            bool barrier = false, written = false;
            for (const ListState* ls : submission) {
                const auto b = ls->states.lower_bound({res, 0});
                barrier = barrier || (b != ls->states.end() && b->first.first == res);
                written = written || ls->allWritesFull ||
                          std::find(ls->allWrites.begin(), ls->allWrites.end(), res) != ls->allWrites.end();
            }
            const char* asIs =
                read_as_is_refusal(static_cast<uint32_t>(real_desc(res).Flags), allFollowed, barrier, written);
            if (asIs) {
                why = w;
                break;
            }
            static SeenOnce<const void*, 32> asIsSaid;
            static std::mutex asIsLock;
            bool tell = false;
            {
                std::lock_guard<std::mutex> lock(asIsLock);
                tell = asIsSaid.first(res);
            }
            if (tell)
                logf(
                    "d3d12 multiview: focus aa: deferred: %s read as it is (made read-only, no barrier on it or write "
                    "to it in the game's submission, which read it there: COMMON promoted implicitly, or a read "
                    "state; no barrier of ours), not refused for: %s",
                    describe_read(res, whyAt < readWhere.size() ? readWhere[whyAt] : UINT32_MAX).c_str(), w);
            continue;
        }
        if (st & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) continue;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    }
    if (why) {
        submitBook = nullptr;
        submitQueue = nullptr;
        submitLastQueue = nullptr;
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        aa_count("deferred: the final pass not drawn again (a texture it reads)");
        if (say(kSayFocusAaDeferred, 8)) {
            const std::string what =
                whyAt < reads.size()
                    ? describe_read(reads[whyAt], whyAt < readWhere.size() ? readWhere[whyAt] : UINT32_MAX)
                    : std::string("(a later list)");
            logf(
                "d3d12 multiview: focus aa: the final pass not drawn again in our deferred list: %s: %s (its redraw in "
                "the game's list stands, no focus AA this frame)",
                why, what.c_str());
        }
        return dropJobs("deferred: its final pass can't be drawn again exactly (the line above)");
    }
    aa_book_done();  // (from here: our list's recording, the focus AA, the submission)
    Own own;
    ID3D12GraphicsCommandList* l = r->list.Get();
    deferredRecording = l;
    struct NotRecording {
        ~NotRecording() { deferredRecording = nullptr; }
    } notRecording;
    if (FAILED(r->alloc[slot]->Reset()) || FAILED(l->Reset(r->alloc[slot].Get(), nullptr))) {
        submitBook = nullptr;
        submitQueue = nullptr;
        submitLastQueue = nullptr;
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        return dropJobs("deferred: our list didn't reset");
    }
    const uint64_t timedList = prof::begin(l);  // (the GPU profile: our list whole, and its parts below)
    uint64_t done = 0;
    if (f.plan.sceneTex && !mine.empty() && packingFound.load(std::memory_order_relaxed)) {
        const uint64_t timedCam = prof::begin(l);
        const char* no = camera_motion(l, f, finals.back().readRefs);
        prof::end(l, timedCam, prof::kDeferredPrep);
        if (no) {  // (without it the ground would smear)
            if (say(kSayFocusAaCamera, 8)) logf("d3d12 multiview: focus aa: %s: no focus AA this frame", no);
            aaSpliceDropped.fetch_add(mine.size(), std::memory_order_relaxed);
            for (size_t i = 0; i < mine.size(); ++i) aa_count(no);
            mine.clear();
        }
    }
    for (const AaJob& j : mine) {
        if (j.frame + 1 < f.frame) {  // (queued more than a frame before this final pass: not this frame's)
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("deferred: queued more than a frame before the final pass");
            continue;
        }
        // Our list runs after the game's whole submission and the final pass we draw again reads its rooms as they
        // are then: the focus AA takes the same end-of-submission contents. A room written after the trigger is
        // named once (what wrote it, which slices), not refused.
        say_written_after(j, seqOf);
        // The chain off: the final pass reads our scene copy, so the work is "ours in, ours out" (deferred_ours).
        const bool oursPath = f.plan.sceneTex != nullptr;
        if (!oursPath && std::find(f.reads.begin(), f.reads.end(), j.target) == f.reads.end()) {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("deferred: its hand-back target isn't read by the final pass (the AA would never be seen)");
            if (say(kSayFocusAaTargetNotRead, 4))
                logf(
                    "d3d12 multiview: focus aa: eye %d's hand-back target %p isn't among the final pass's %zu reads: "
                    "not done",
                    j.eye, static_cast<void*>(j.target), f.reads.size());
            continue;
        }
        FocusAaInputs a;
        a.list = l;
        a.eye = j.eye;
        a.colour = j.in[0], a.depth = j.in[1], a.motion = j.in[2];
        a.gameOutput = j.target;
        a.gameOutputState = -1;  // (the book's)
        a.jitter[0] = j.jitter[0], a.jitter[1] = j.jitter[1];
        a.motionScale[0] = j.motionScale[0], a.motionScale[1] = j.motionScale[1];
        a.flags = j.flags;
        a.exactOnly = true;
        if (oursPath) {
            const char* no = deferred_ours(j, f, a, finals.back().readRefs);
            if (no) {
                aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
                aa_count(no);
                if (say(kSayFocusAaOurs, 8))
                    logf("d3d12 multiview: focus aa: deferred: eye %d not done: %s", j.eye, no);
                continue;
            }
        }
        if (j.exposure) {
            const uint64_t timedExposure = prof::begin(l);
            deferred_exposure(l, j, a);
            prof::end(l, timedExposure, prof::kDeferredPrep);
        }
        spliceGameList = j.gameList;  // (the mod's upscaler matches the trigger's list: FocusUpscale::gameList)
        const uint64_t timed = prof::begin(l);
        const int ran = focus_aa(a);
        prof::end(l, timed, prof::kUpscale);
        spliceGameList = nullptr;
        if (ran == 1) {
            ++done;
            shown.aa[j.eye & 1] = true;
            aaSiteDone[j.site].fetch_add(1, std::memory_order_relaxed);
            aaRanFrame[j.eye].store(j.frame, std::memory_order_relaxed);
        } else {
            aaSpliceDropped.fetch_add(1, std::memory_order_relaxed);
            aa_count("deferred: focus_aa refused (its line says why)");
        }
    }
    submitBook = nullptr;
    submitQueue = nullptr;
    submitLastQueue = nullptr;
    bool redrawn = false;
    // One captured pass drawn again: its state bound, into `rtvs` over its viewport.
    const auto redraw = [&](const FinalCapture& c, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, UINT nRtv) {
        l->SetDescriptorHeaps(c.heapN, c.heaps);
        l->SetGraphicsRootSignature(c.root.Get());
        l->SetPipelineState(c.pso.Get());
        for (UINT i = 0; i < c.shape->params.size() && i < 64; ++i) {
            const TableShape& ts = c.shape->params[i];
            switch (ts.type) {
                case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                    if (c.tables[i]) l->SetGraphicsRootDescriptorTable(i, {c.tables[i]});
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                    if (ts.constants && !c.consts.empty())
                        l->SetGraphicsRoot32BitConstants(i, ts.constants, &c.consts[i * 64], 0);
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_CBV:
                    if (c.cbv[i]) l->SetGraphicsRootConstantBufferView(i, c.cbv[i]);
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_SRV:
                    if (c.srv[i]) l->SetGraphicsRootShaderResourceView(i, c.srv[i]);
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_UAV:
                    if (c.uav[i]) l->SetGraphicsRootUnorderedAccessView(i, c.uav[i]);
                    break;
                default:
                    break;
            }
        }
        l->IASetPrimitiveTopology(c.topology);
        for (UINT v = 0; v < 16; ++v)
            if (c.vbMask >> v & 1) l->IASetVertexBuffers(v, 1, &c.vbs[v]);
        if (c.hasIb) l->IASetIndexBuffer(&c.ib);
        l->OMSetRenderTargets(nRtv, rtvs, FALSE, nullptr);
        l->RSSetViewports(1, &c.plan.vp);
        l->RSSetScissorRects(1, &c.plan.sc);
        l->OMSetBlendFactor(c.blend);
        l->OMSetStencilRef(c.stencilRef);
        if (c.viewMaskSet) {
            ComPtr<ID3D12GraphicsCommandList1> l1;
            if (SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l1)))) l1->SetViewInstanceMask(c.viewMask);
        }
        if (c.shadingRateSet) {
            ComPtr<ID3D12GraphicsCommandList5> l5;
            if (SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l5)))) l5->RSSetShadingRate(c.shadingRate, c.combiners);
        }
        if (c.draw.indexed)
            l->DrawIndexedInstanced(c.draw.count, c.draw.instances, c.draw.start, c.draw.baseVertex,
                                    c.draw.startInstance);
        else
            l->DrawInstanced(c.draw.count, c.draw.instances, c.draw.start, c.draw.startInstance);
    };
    {
        if (!to.empty()) {
            const uint64_t timedTo = prof::begin(l);
            barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
            prof::end(l, timedTo, prof::kDeferredPrep);
        }
        // The display tail first (the chain off): each pass into its rooms' slice 1, the first reading the scene copy
        // the focus AA just wrote; then the final pass reads them.
        const uint64_t timedTail = f.tail.empty() ? 0 : prof::begin(l);
        for (const FinalCapture& t : f.tail) {
            std::vector<D3D12_RESOURCE_BARRIER> rt, unrt;
            if (t.tailOurs) {  // (ours, at rest: drawn into, back to rest)
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {t.tailOurs.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kTailOursRest,
                                D3D12_RESOURCE_STATE_RENDER_TARGET};
                barrierOriginal(l, 1, &b);
                redraw(t, t.tailRtvs, t.tailRtN);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                barrierOriginal(l, 1, &b);
                continue;
            }
            for (ID3D12Resource* x : t.tailTargets) {
                D3D12_RESOURCE_STATES now = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;  // (as `to` left it)
                for (const D3D12_RESOURCE_BARRIER& b : back)
                    if (b.Transition.pResource == x) now = b.Transition.StateBefore;
                if (std::none_of(to.begin(), to.end(),
                                 [&](const D3D12_RESOURCE_BARRIER& b) { return b.Transition.pResource == x; })) {
                    const char* w = "";
                    if (!deferred_read_state(x, now, w)) now = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                }
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {x, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, now, D3D12_RESOURCE_STATE_RENDER_TARGET};
                rt.push_back(b);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                unrt.push_back(b);
            }
            if (!rt.empty()) barrierOriginal(l, static_cast<UINT>(rt.size()), rt.data());
            redraw(t, t.tailRtvs, t.tailRtN);
            if (!unrt.empty()) barrierOriginal(l, static_cast<UINT>(unrt.size()), unrt.data());
        }
        if (!f.tail.empty() && say(kSayTailDeferred, 8))
            logf(
                "d3d12 multiview: post: focus aa: the display tail's %zu pass(es) drawn again in our deferred list "
                "before the final pass (the first from the scene copy with the focus AA in it)",
                f.tail.size());
        prof::end(l, timedTail, prof::kTailDeferred);
        const uint64_t timedFinal = prof::begin(l);
        redraw(f, &f.plan.oursRtv, 1);
        prof::end(l, timedFinal, prof::kFinalDeferred);
        if (!back.empty()) barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
        // (no post-draw or final-pass counts: the game list's redraw of this pass counted them)
        DXGI_FORMAT copyFormat;
        {
            std::lock_guard<std::mutex> lock(post.finalLock);
            copyFormat = post.finalCopy;
        }
        const uint64_t timedPublish = prof::begin(l);
        final_publish(l, f.plan, f.finalTarget, copyFormat, true);
        prof::end(l, timedPublish, prof::kFinalPublish);
        redrawn = true;
    }
    prof::end(l, timedList, prof::kDeferredList);
    if (FAILED(l->Close())) {
        aaFinalsRefused.fetch_add(1, std::memory_order_relaxed);
        aa_count("deferred: our list didn't close");
        shown.aa[0] = shown.aa[1] = false;
        return;
    }
    ID3D12CommandList* ours[] = {l};
    executeOriginal(q, 1, ours);
    q->Signal(r->fence.Get(), ++r->counter);
    r->value[slot] = r->counter;
    ++r->next;
    {
        std::lock_guard<std::mutex> lock(deferredLastLock);
        deferredLastFence = r->fence;
        deferredLastQueue = q;
        deferredLastValue = r->counter;
        deferredLastFrame = frames.load(std::memory_order_relaxed);  // (frame() closes this frame next)
        deferredLastDevice = r->device;
    }
    r->held[slot].push_back(std::move(finals.back()));  // (until this slot's fence passed)
    aaDeferredLists.fetch_add(1, std::memory_order_relaxed);
    if (redrawn) aaFinalsDone.fetch_add(1, std::memory_order_relaxed);
    aaSpliced.fetch_add(done, std::memory_order_relaxed);
    if (say(kSayFocusAaDeferred, 8))
        logf(
            "d3d12 multiview: focus aa: deferred list submitted after the game's submission on queue %p: %llu focus "
            "view(s) anti-aliased, final pass %s",
            static_cast<void*>(q), static_cast<unsigned long long>(done), redrawn ? "drawn again" : "NOT drawn again");
}

std::mutex submitLocksLock;
// (recursive: a mod's upscaler inside our deferred list may submit its own work on that queue through this hook)
std::unordered_map<const void*, std::unique_ptr<std::recursive_mutex>> submitLocks;  // (never freed: a few queues)
std::recursive_mutex& submit_lock(const void* q) {
    std::lock_guard<std::mutex> lock(submitLocksLock);
    std::unique_ptr<std::recursive_mutex>& m = submitLocks[q];
    if (!m) m = std::make_unique<std::recursive_mutex>();
    return *m;
}
void STDMETHODCALLTYPE executeHook(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    if (ownCalls || !n || !cmds) return executeOriginal(q, n, cmds);
    // (focus_aa's triggers: the book's update, the game's call, our deferred list and our fence one step per queue,
    // so two threads submitting on one queue never leave the book ahead of what ran)
    std::unique_lock<std::recursive_mutex> ordered;
    if (aa_auto()) ordered = std::unique_lock<std::recursive_mutex>(submit_lock(q));
    note_submitted(q, n, cmds);  // (the states those lists' barriers leave: the queue's book, for our deferred list)
    // The game's whole submission as it made it, then focus_aa's deferred list (before our fence's signal: the ring
    // slots our redraw's tables use stay ours until it ran).
    const auto run = [&] {
        executeOriginal(q, n, cmds);
        aa_deferred(q, n, cmds);
    };
    if (focusCullMode.load(std::memory_order_relaxed) == 1) cull_submitted(n, cmds);  // (stage 3's order check)
    std::vector<ListState*> ours;
    AcquireSRWLockShared(&listLock);
    for (UINT i = 0; i < n; ++i) {
        // (a graphics list's ID3D12CommandList is the same object: the key the hooks keep its state by)
        const auto it = lists.find(reinterpret_cast<List*>(cmds[i]));
        if (it != lists.end() && it->second && (!it->second->ringUses.empty() || !it->second->probes.empty()))
            ours.push_back(it->second.get());
    }
    ReleaseSRWLockShared(&listLock);
    if (ours.empty()) return run();
    if (opts.ringByFrames) {  // (stamped with the frame: free kRingFrames frames on, completed_values)
        if (!ringByFramesSaid.exchange(true))
            logf(
                "d3d12 multiview: our ring slots (heap tail, argument ring) freed %llu frames after their submission "
                "(no fence of ours on the game's queues: ace_multiview_ring_by_frames=1, or the hook refused)",
                static_cast<unsigned long long>(kRingFrames));
        stamp_lists(ours, 0, frames.load(std::memory_order_relaxed) + 1);
        return run();
    }
    const int qi = queue_index(q);
    if (qi < 0) {
        stamp_lists(ours, -1, 0);
        return run();
    }
    QueueFence& f = queueFences[qi];
    AcquireSRWLockExclusive(&f.signalLock);  // (two threads submitting on one queue: signalled in value order)
    const uint64_t value = f.value.fetch_add(1) + 1;
    stamp_lists(ours, qi, value);
    run();
    {
        Own own;
        q->Signal(f.fence.Get(), value);
    }
    ReleaseSRWLockExclusive(&f.signalLock);
}

// Enhanced barriers and render passes: slice 1's states can't be followed through them (the game names its own
// subresource ranges and layouts). On a room texture: off for the session, as the game asks from here on.
void STDMETHODCALLTYPE enhancedBarrierHook(ID3D12GraphicsCommandList7* l, UINT32 n, const D3D12_BARRIER_GROUP* groups) {
    HookClock clock(kHookLists);
    if (!ownCalls) ei_cut(state_of(l), kEiCutBarrier);  // (its buffer barriers' states aren't followed)
    if (!ownCalls && groups && aa_auto()) {  // (a texture an enhanced barrier names: its state isn't followed)
        AcquireSRWLockExclusive(&createdLock);
        for (UINT32 g = 0; g < n; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE)
                for (UINT32 i = 0; i < groups[g].NumBarriers; ++i)
                    enhancedNamed.insert(groups[g].pTextureBarriers[i].pResource);
        ReleaseSRWLockExclusive(&createdLock);
    }
    if (!ownCalls && groups && cull_on())  // (focus culling: a culling buffer's enhanced barrier isn't mirrored)
        for (UINT32 g = 0; g < n; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_BUFFER)
                for (UINT32 i = 0; i < groups[g].NumBarriers; ++i)
                    if (cull_followed(groups[g].pBufferBarriers[i].pResource))
                        cull_off(
                            "the game used an enhanced barrier on a culling buffer (only legacy barriers are "
                            "mirrored onto ours)");
    if (!ownCalls && groups && !failed.load(std::memory_order_relaxed))
        for (UINT32 g = 0; g < n; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE)
                for (UINT32 i = 0; i < groups[g].NumBarriers; ++i)
                    if (room_of(groups[g].pTextureBarriers[i].pResource)) {
                        fail_safe(
                            "the game used enhanced barriers on a room texture (slice 1's layout can't be followed)");
                        break;
                    }
    enhancedBarrierOriginal(l, n, groups);
}
void STDMETHODCALLTYPE renderPassHook(ID3D12GraphicsCommandList4* l, UINT n,
                                      const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
                                      const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS flags) {
    HookClock clock(kHookLists);
    if (!ownCalls) state_of(l).renderPass = true;
    if (!ownCalls && !failed.load(std::memory_order_relaxed)) {
        View v;
        bool room = ds && view_of(ds->cpuDescriptor, v);
        for (UINT i = 0; i < n && rts && !room; ++i) room = view_of(rts[i].cpuDescriptor, v);
        if (room)
            fail_safe("the game began a render pass on a room texture (its targets can't be bound through our views)");
    }
    renderPassOriginal(l, n, rts, ds, flags);
}

// focus_aa: a render pass ends (no dispatch or copy of ours is recorded inside one).
using EndPassFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*);
EndPassFn endPassOriginal;
void STDMETHODCALLTYPE endPassHook(ID3D12GraphicsCommandList4* l) {
    if (!ownCalls) state_of(l).renderPass = false;
    endPassOriginal(l);
}

constexpr char kTonemap[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
cbuffer M : register(b0) { uint passThrough; };
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
    float3 c = max(src[p].rgb, 0);
    // The game's final output as it is (F1b post); the debug view: Reinhard, then about gamma 2 (no post run).
    dst[p] = passThrough ? float4(saturate(src[p].rgb), 1) : float4(sqrt(c / (1 + c)), 1);
})";

bool debug_setup() {
    if (debug.pso) return true;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kTonemap, sizeof(kTonemap) - 1, "mv12_tonemap", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &code, &errors)))
        return false;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, ranges};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 1};
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(
            rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&debug.root))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = debug.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&debug.pso))) ||
        FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&debug.heap))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&debug.fence))))
        return false;
    for (auto& a : debug.allocators)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, debug.allocators[0].Get(), nullptr,
                                         IID_PPV_ARGS(&debug.list))))
        return false;
    debug.list->Close();
    return true;
}

std::string hash_name(const D3D12_SHADER_BYTECODE& b) {
    if (!b.pShaderBytecode || b.BytecodeLength < 20) return "none";
    const auto* p = static_cast<const uint8_t*>(b.pShaderBytecode);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < b.BytecodeLength; ++i) h = (h ^ p[i]) * 1099511628211ull;
    char t[24];
    std::snprintf(t, sizeof(t), "%016llx", static_cast<unsigned long long>(h));
    return t;
}
bool read_file(const std::filesystem::path& f, std::vector<uint8_t>& out) {
    std::ifstream in(f, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), {});
    return true;
}
// Written whole or not at all: a temporary file, then renamed over the name (a reader never sees half a file).
bool write_file(const std::filesystem::path& f, const std::vector<uint8_t>& data) {
    const std::filesystem::path tmp = f.wstring() + L".tmp" + std::to_wstring(GetCurrentThreadId());
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out) return false;
    }
    if (!MoveFileExW(tmp.c_str(), f.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

}  // namespace

// ---- the pieces ----

bool append_root_cbv(const void* blob, size_t size, uint32_t reg, uint32_t space, std::vector<uint8_t>& out,
                     uint32_t& index, std::string& why) {
    uint32_t none = 0;
    return append_root_params(blob, size, reg, space, 0, out, index, none, why);
}

bool append_root_params(const void* blob, size_t size, uint32_t reg, uint32_t space, uint32_t maskSpace,
                        std::vector<uint8_t>& out, uint32_t& index, uint32_t& maskIndex, std::string& why) {
    maskIndex = UINT32_MAX;
    ComPtr<ID3D12VersionedRootSignatureDeserializer> des;
    if (!blob || !size || FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&des)))) {
        why = "not a root signature D3D12 reads";
        return false;
    }
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    if (FAILED(des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) || !v) {
        why = "its 1.1 form unavailable";
        return false;
    }
    const D3D12_ROOT_SIGNATURE_DESC1& d = v->Desc_1_1;
    if (d.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) {
        why = "a local root signature";
        return false;
    }
    uint32_t dwords = 0;
    bool maskSpaceUsed = false;  // (the mask table's space taken by the game: no table, its twins read no masks)
    for (UINT i = 0; i < d.NumParameters; ++i) {
        const D3D12_ROOT_PARAMETER1& p = d.pParameters[i];
        switch (p.ParameterType) {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                dwords += 1;
                for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r)
                    maskSpaceUsed = maskSpaceUsed || p.DescriptorTable.pDescriptorRanges[r].RegisterSpace == maskSpace;
                for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r)
                    if (p.DescriptorTable.pDescriptorRanges[r].RegisterSpace == space) {
                        why = "register space " + std::to_string(space) + " already used";
                        return false;
                    }
                break;
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                dwords += p.Constants.Num32BitValues;
                if (p.Constants.RegisterSpace == space) {
                    why = "register space " + std::to_string(space) + " already used";
                    return false;
                }
                break;
            default:
                dwords += 2;
                if (p.Descriptor.RegisterSpace == space) {
                    why = "register space " + std::to_string(space) + " already used";
                    return false;
                }
                break;
        }
    }
    for (UINT i = 0; i < d.NumStaticSamplers; ++i)
        if (d.pStaticSamplers[i].RegisterSpace == space) {
            why = "register space " + std::to_string(space) + " already used (a static sampler)";
            return false;
        }
    if (dwords + 2 > 64) {
        why = "its 64-DWORD budget full (" + std::to_string(dwords) + " used)";
        return false;
    }
    std::vector<D3D12_ROOT_PARAMETER1> params(d.pParameters, d.pParameters + d.NumParameters);
    D3D12_ROOT_PARAMETER1 ours{};
    ours.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    ours.Descriptor = {reg, space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE};
    ours.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params.push_back(ours);
    // Focus screen masks: our table of slice-1 views (8 SRVs, pixel stage), after our CBV; the game's root signature
    // keeps its own parameters as they were.
    const D3D12_DESCRIPTOR_RANGE1 maskRange{
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
        dxil::kMaskSlots,
        0,
        maskSpace,
        D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
        0};
    if (maskSpace && !maskSpaceUsed && dwords + 3 <= 64) {
        for (UINT i = 0; i < d.NumStaticSamplers; ++i)
            maskSpaceUsed = maskSpaceUsed || d.pStaticSamplers[i].RegisterSpace == maskSpace;
        if (!maskSpaceUsed) {
            D3D12_ROOT_PARAMETER1 table{};
            table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            table.DescriptorTable = {1, &maskRange};
            table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            params.push_back(table);
            maskIndex = d.NumParameters + 1;
        }
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC copy{};
    copy.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    copy.Desc_1_1 = d;
    copy.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
    copy.Desc_1_1.pParameters = params.data();
    ComPtr<ID3DBlob> serialized, errors;
    if (FAILED(D3D12SerializeVersionedRootSignature(&copy, &serialized, &errors))) {
        why = errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize())
                     : "serializing failed";
        return false;
    }
    const auto* p = static_cast<const uint8_t*>(serialized->GetBufferPointer());
    out.assign(p, p + serialized->GetBufferSize());
    index = d.NumParameters;
    return true;
}

bool is_stereo_vs(const D3D12_SHADER_BYTECODE& vs) {
    return stereo_signature(vs.pShaderBytecode, vs.BytecodeLength);
}

std::string twin_cache_key(const D3D12_SHADER_BYTECODE& vs, const D3D12_SHADER_BYTECODE& ps, uint32_t space,
                           uint32_t reg, uint32_t version, bool perEye, bool screenMasks, bool focusFlag,
                           bool mipBias) {
    // The options the twin rewrite runs with (twin_shaders), hashed: a change to them names new files too.
    char options[128];
    std::snprintf(options, sizeof(options),
                  perEye      ? "per-eye-pair flag array view first1 s%u r%u"
                  : focusFlag ? "stereo-quad flag array view first2 s%u r%u"
                              : "stereo-quad doubled array view first2 s%u r%u",
                  space, reg);
    if (screenMasks)  // (the focus screen masks' rules: their own files; without them the names stay as they were)
        std::snprintf(options + std::strlen(options), sizeof(options) - std::strlen(options), " masks%u-r3%s",
                      dxil::kMaskSpace, perEye ? " producer" : "");  // (r2: each read checks its own index)
    if (mipBias)  // (the per-view mip bias: their own files)
        std::snprintf(options + std::strlen(options), sizeof(options) - std::strlen(options), " mipbias-r1");
    const D3D12_SHADER_BYTECODE o{options, std::strlen(options)};
    return hash_name(vs) + "-" + hash_name(ps) + "-v" + std::to_string(version) + "-" + hash_name(o).substr(0, 8);
}

// Focus screen masks: what a twin's rules did, beside its shaders in the cache (a text file: the reads, the producer's
// bindings), so a cache hit knows it without a rewrite.
std::string masks_text(const TwinShaders& t) {
    std::string out = "reads " + std::to_string(t.maskReads.size()) + "\n";
    for (const dxil::MaskRead& r : t.maskReads)
        out += std::to_string(r.cbSpace) + " " + std::to_string(r.cbReg) + " " + std::to_string(r.reg) + " " +
               std::to_string(r.comp) + " " + std::to_string(r.srvSpace) + " " + std::to_string(r.srvLower) + " " +
               std::to_string(r.slot) + "\n";
    out += "producer " + std::to_string(t.producer ? 1 : 0) + "\nmapped " + std::to_string(t.producerMapped.size());
    for (const uint32_t b : t.producerMapped) out += " " + std::to_string(b);
    out += "\nunmapped " + std::to_string(t.producerUnmapped.size());
    for (const uint32_t b : t.producerUnmapped) out += " " + std::to_string(b);
    return out + "\nwhy " + t.producerWhy + "\n";
}
bool masks_parse(const std::vector<uint8_t>& bytes, TwinShaders& t) {
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    std::string word;
    size_t n = 0;
    if (!(in >> word >> n) || word != "reads" || n > 64) return false;
    t.maskReads.resize(n);
    for (dxil::MaskRead& r : t.maskReads)  // (a damaged file: a rewrite instead)
        if (!(in >> r.cbSpace >> r.cbReg >> r.reg >> r.comp >> r.srvSpace >> r.srvLower >> r.slot) || r.reg < 0 ||
            r.reg >= 4096 || r.comp < 0 || r.comp > 3 || r.slot != dxil::mask_slot(r.reg, r.comp))
            return false;
    int producer = 0;
    if (!(in >> word >> producer) || word != "producer") return false;
    t.producer = producer != 0;
    for (auto* list : {&t.producerMapped, &t.producerUnmapped}) {
        if (!(in >> word >> n) || n > 64) return false;
        list->resize(n);
        for (uint32_t& b : *list)
            if (!(in >> b)) return false;
    }
    if (!(in >> word) || word != "why") return false;
    std::getline(in, t.producerWhy);
    if (!t.producerWhy.empty() && t.producerWhy[0] == ' ') t.producerWhy.erase(0, 1);
    return !(t.producer && t.producerMapped.empty());
}

// Texture detail per view: whether a cached twin's pixel shader carries the bias ("biased <samples>", or "without
// <why>"), beside its shaders.
bool bias_parse(const std::vector<uint8_t>& bytes, TwinShaders& t) {
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    std::string word;
    if (!(in >> word)) return false;
    if (word == "biased") return static_cast<bool>(in >> t.biasedSamples) && (t.biased = true);
    if (word != "without") return false;
    std::getline(in, t.biasWhy);
    if (!t.biasWhy.empty() && t.biasWhy[0] == ' ') t.biasWhy.erase(0, 1);
    return !t.biasWhy.empty();
}

TwinShaders twin_shaders(const D3D12_SHADER_BYTECODE& vs, const D3D12_SHADER_BYTECODE& ps, uint32_t space, uint32_t reg,
                         const std::wstring& cacheDir, bool perEye, bool screenMasks, bool focusFlag, bool mipBias) {
    TwinShaders t;
    const std::string key =
        twin_cache_key(vs, ps, space, reg, kTwinRewriteVersion, perEye, screenMasks, focusFlag, mipBias);
    const std::filesystem::path dir(cacheDir);
    if (!cacheDir.empty()) {
        std::vector<uint8_t> v, p, mk, bk;
        if (read_file(dir / (key + ".vs.dxil"), v) && read_file(dir / (key + ".ps.dxil"), p) &&
            dxil::is_dxil_container(v.data(), v.size()) && (p.empty() || dxil::is_dxil_container(p.data(), p.size())) &&
            (!screenMasks || (read_file(dir / (key + ".masks.txt"), mk) && masks_parse(mk, t))) &&
            (!mipBias || (read_file(dir / (key + ".bias.txt"), bk) && bias_parse(bk, t)))) {
            t.vs = std::move(v);
            t.ps = std::move(p);
            t.fromCache = true;
            return t;
        }
        t = TwinShaders{};  // (a sidecar half read: a rewrite)
    }
    const dxil::DxcStatus& dxc = dxil::dxc_load();
    if (!dxc.compiler) {
        t.why = "no dxcompiler.dll (" + dxc.error + ")";
        return t;
    }
    dxil::Options o;
    o.transform = perEye ? dxil::Transform::kPerEyeToPair : dxil::Transform::kStereoToQuad;
    // (a stereo twin is drawn with doubled instances: its focus is the instance's bit 0; a focus-flag one, row 6.x)
    o.focusFromFlag = perEye || focusFlag;
    o.arrayIndex = true;
    o.viewOutput = true;  // the view on a row free in both the VS's outputs and the PS's inputs
    int vsIn = 0, vsOut = 0, psIn = 0, psOut = 0;
    dxil::signature_free_rows(static_cast<const uint8_t*>(vs.pShaderBytecode), vs.BytecodeLength, vsIn, vsOut);
    if (ps.pShaderBytecode && ps.BytecodeLength)
        dxil::signature_free_rows(static_cast<const uint8_t*>(ps.pShaderBytecode), ps.BytecodeLength, psIn, psOut);
    o.viewRow = std::max(vsOut, psIn);
    o.space = space;
    o.reg = reg;
    o.hash = dxc.validator ? dxil::Hash::kValidator : dxil::Hash::kBypass;
    t.maskReads.clear();
    t.producerMapped.clear();
    t.producerUnmapped.clear();
    const dxil::Result v = dxil::rewrite(static_cast<const uint8_t*>(vs.pShaderBytecode), vs.BytecodeLength, o);
    if (!v.error.empty()) {
        t.why = "vertex shader: " + v.error;
        return t;
    }
    t.vs = v.container;
    if (ps.pShaderBytecode && ps.BytecodeLength) {
        dxil::Options po = o;
        po.transform = dxil::Transform::kPixelFocusToEye;
        po.firstFocusViewport = perEye ? 1 : 2;
        po.linkedVs = t.vs.data();
        po.linkedVsSize = t.vs.size();
        po.screenMasks = screenMasks;
        po.maskProducer = screenMasks && perEye;  // (the producer is a per-eye pass)
        po.mipBias = mipBias;
        dxil::Result p = dxil::rewrite(static_cast<const uint8_t*>(ps.pShaderBytecode), ps.BytecodeLength, po);
        if (!p.error.empty() && mipBias) {  // (the bias refused: the twin as before, without it)
            t.biasWhy = p.error;
            po.mipBias = false;
            p = dxil::rewrite(static_cast<const uint8_t*>(ps.pShaderBytecode), ps.BytecodeLength, po);
        }
        if (!p.error.empty()) {
            t.why = "pixel shader: " + p.error;
            t.vs.clear();
            return t;
        }
        if (p.changed) t.ps = p.container;
        t.maskReads = p.maskReads;
        t.producer = p.producer;
        t.producerMapped = p.producerMapped;
        t.producerUnmapped = p.producerUnmapped;
        t.producerWhy = p.producerWhy;
        t.biasedSamples = p.mipBiased;
    } else if (mipBias) {
        t.biasWhy = "no pixel shader";
    }
    t.biased = mipBias && t.biasWhy.empty();
    if (!cacheDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        // The pixel shader first: the vertex shader's file is what says the pair is whole.
        const std::string mk = screenMasks ? masks_text(t) : std::string();
        const std::string bk =
            t.biased ? "biased " + std::to_string(t.biasedSamples) + "\n" : "without " + t.biasWhy + "\n";
        if ((screenMasks && !write_file(dir / (key + ".masks.txt"), std::vector<uint8_t>(mk.begin(), mk.end()))) ||
            (mipBias && !write_file(dir / (key + ".bias.txt"), std::vector<uint8_t>(bk.begin(), bk.end()))) ||
            !write_file(dir / (key + ".ps.dxil"), t.ps) || !write_file(dir / (key + ".vs.dxil"), t.vs))
            logf("d3d12 multiview: the twin cache %ls isn't writable: twins are rewritten each launch",
                 cacheDir.c_str());
    }
    return t;
}

// ---- start, session, frames ----

// The queue's ExecuteCommandLists (F1b: our heap-tail slots and probes stamped with our fence as the game submits).
bool hook_queue(ID3D12Device* d) {
    ComPtr<ID3D12CommandQueue> q;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    return SUCCEEDED(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) &&
           vtable_hook(*reinterpret_cast<void***>(q.Get()), simqvfr_slot_ExecuteCommandLists(), &executeHook,
                       &executeOriginal);
}

uint32_t askedStages = 0;  // the stages the mod asked for at early (the tests switch opts.stages after)
bool early(const Options& o) {
    if (hooked.load()) return true;
    opts = o;
    if (!opts.executeHook) opts.ringByFrames = true;  // (no submission seen: slots freed by frames)
    if (opts.postChain && !opts.roomsExtra) {  // (the chain's compute outputs and copy destinations need their slice)
        opts.roomsExtra = true;
        log_line(
            "d3d12 multiview: rooms for UAV and plain atlas textures ON: the post chain needs them "
            "(ace_multiview_post_chain=1 turns ace_multiview_rooms_extra on)");
    }
    askedStages = o.stages;
    mipTwins.store(opts.peripheryMip);
    log_line(opts.peripheryMip
                 ? "d3d12 multiview: periphery texture detail: ON (the mod's opt-in): every stereo twin's pixel shader "
                   "adds a per-view mip bias to its implicit-LOD samples (the eyes' live, the focus views' 0); split "
                   "lists draw their eyes by the focus-flag twin; per-eye draws stay the game's"
                 : "d3d12 multiview: periphery texture detail: off (no mod opt-in, or ace_multiview_periphery_mip=0): "
                   "the twins sample as the game");
    // Focus screen masks need the heap tail (stage post: our tables live there) and stage per eye (the producer's draw).
    const uint32_t maskStages = kStagePost | kStagePerEye;
    if (opts.screenMasks && ((opts.stages & maskStages) != maskStages || !opts.heapTail)) {
        opts.screenMasks = false;
        log_line(
            "d3d12 multiview: screen masks: OFF: they need stages post and per eye and the heap tail (the focus "
            "views read the eye masks)");
    } else if (opts.screenMasks) {
        log_line(
            "d3d12 multiview: screen masks: ON (focus_screen_masks=1): mask producers made again per eye into the "
            "focus views, the focus twins' mask reads through our table (t0-t7 space998); each index's decision "
            "logged once, a per-second line");
    }
    logf(
        "d3d12 multiview: bisect switches: heap tail %s, heap GetDesc narrowed %s, ExecuteCommandLists hook %s, "
        "rooms for UAV and plain textures %s, slice-1 copies %s",
        o.heapTail ? "on" : "OFF", o.heapGetDesc ? "on" : "OFF", o.executeHook ? "on" : "OFF",
        opts.roomsExtra ? "on" : "OFF (render targets and depth only)", o.sliceCopies ? "on" : "OFF");
    if (o.vramGuardPercent)
        logf(
            "d3d12 multiview: memory guard %u%% of the process's video memory budget "
            "(ace_multiview_vram_guard_percent; 0 off): a room or a texture of ours past it is made as the game asked "
            "or left out; a frame past it turns the focus views and stages off for the session",
            o.vramGuardPercent);
    else
        log_line("d3d12 multiview: memory guard OFF (ace_multiview_vram_guard_percent=0)");
    logf("d3d12 multiview: safe validation %s (ace_multiview_validate); heap-tail slots freed by %s",
         o.validate ? "on: each copy, resolve, view and barrier of ours checked against the real desc first, one past "
                      "it refused"
                    : "OFF",
         opts.ringByFrames ? "frames counted (ace_multiview_ring_by_frames=1, or no ExecuteCommandLists hook)"
                           : "a fence of ours on the game's queues");
    logf("d3d12 multiview: post chain %s",
         o.postChain ? "ON (ace_multiview_post_chain=1): every post pass made again on slice 1, the final pass fed "
                       "from that chain"
                     : "off: only the final pass made again, its colour inputs read from the stereo-drawn scene "
                       "colour's slice 1 (the passes between skipped for the focus views; "
                       "ace_multiview_post_chain=1 for the chain)");
    logf(
        "d3d12 multiview: four views by instance doubling: a stereo draw under its twin is one draw of twice the "
        "instances (focus = instance bit 0, the game's id above it; per-instance step rates x2, StartInstanceLocation "
        "as given), an ExecuteIndirect runs from our copy of its arguments with InstanceCount x2; all or none: a "
        "list doubles every stereo draw or none (on after %u clean frames, off with a blocker or a pending twin); "
        "rooms: %s",
        doublingFrames.load(),
        opts.roomsExtra ? "render targets, depth, UAV and plain atlas textures" : "render targets and depth only");
    logf("d3d12 multiview: ExecuteIndirect argument copies %s",
         o.eiBatch ? "batched (ace_multiview_ei_batch=1): one dispatch of ours a run of doubled ExecuteIndirects that "
                     "read the same buffers with no write to them between"
                   : "one dispatch of ours before each doubled ExecuteIndirect (ace_multiview_ei_batch=0)");
    focusCullMode.store(o.focusCull);
    focusCullProofMode.store(o.focusCullProof);
    if (o.focusCull)
        logf("d3d12 multiview: focus cull %u (ace_multiview_focus_cull): %s; margin x%.2f; proof %u (%s)", o.focusCull,
             o.focusCull == 1
                 ? "the game's instance culling run again for the focus boxes into buffers of ours, and every "
                   "stereo draw of a doubling list split (the eyes by the game's pipeline, the focus views by its "
                   "focus-flag twin)"
                 : "every stereo draw of a doubling list split (the eyes by the game's pipeline, the focus views "
                   "by its focus-flag twin), no culling",
             o.focusCullMarginPercent / 100.0, o.focusCullProof,
             o.focusCullProof == 1   ? "the game's frustums kept: our commands must equal the game's"
             : o.focusCullProof == 2 ? "ours must never hold more instances than the game's"
                                     : "off");
    HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12) d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using CreateFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    const auto create = d3d12 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> d;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)))) {
        log_line("d3d12 multiview: no D3D12 device of our own to reach the runtime's tables: off");
        return false;
    }
    ComPtr<ID3D12Device2> d2;
    ComPtr<ID3D12Device1> d1;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    ComPtr<ID3D12PipelineLibrary> lib;
    if (FAILED(d.As(&d2)) || FAILED(d.As(&d1)) ||
        FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))) ||
        FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l)))) {
        log_line("d3d12 multiview: this D3D12 lacks ID3D12Device2 or a command list: off");
        return false;
    }
    void** dev = *reinterpret_cast<void***>(d.Get());
    void** list = *reinterpret_cast<void***>(l.Get());
    {  // (focus_aa's deferred redraw: the vtables its state hooks go into, now or when the tests ask)
        aaListVtable = list;
        ComPtr<ID3D12GraphicsCommandList1> l1;
        ComPtr<ID3D12GraphicsCommandList2> l2;
        ComPtr<ID3D12GraphicsCommandList5> l5;
        if (SUCCEEDED(l.As(&l1))) aaList1Vtable = *reinterpret_cast<void***>(l1.Get());
        if (SUCCEEDED(l.As(&l2))) aaList2Vtable = *reinterpret_cast<void***>(l2.Get());
        if (SUCCEEDED(l.As(&l5))) aaList5Vtable = *reinterpret_cast<void***>(l5.Get());
    }
    bool ok =
        vtable_hook(dev, simqvfr_slot_CreateCommittedResource(), &committedHook, &committedOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreatePlacedResource(), &placedHook, &placedOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateRootSignature(), &rootHook, &rootOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateGraphicsPipelineState(), &gfxPsoHook, &gfxPsoOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateComputePipelineState(), &computePsoHook, &computePsoOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreatePipelineState(), &streamPsoHook, &streamPsoOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateRenderTargetView(), &rtvHook, &rtvOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateDepthStencilView(), &dsvHook, &dsvOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateShaderResourceView(), &srvHook, &srvOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateUnorderedAccessView(), &uavHook, &uavOriginal) &&
        vtable_hook(dev, simqvfr_slot_CopyDescriptors(), &copyDescriptorsHook, &copyDescriptorsOriginal) &&
        vtable_hook(dev, simqvfr_slot_CopyDescriptorsSimple(), &copySimpleHook, &copySimpleOriginal) &&
        vtable_hook(dev, simqvfr_slot_CreateCommandList(), &createListHook, &createListOriginal) &&
        vtable_hook(list, simqvfr_slot_Reset(), &resetHook, &resetOriginal) &&
        vtable_hook(list, simqvfr_slot_Close(), &closeHook, &closeOriginal) &&
        vtable_hook(list, simqvfr_slot_SetPipelineState(), &psoHook, &psoOriginal) &&
        vtable_hook(list, simqvfr_slot_SetGraphicsRootSignature(), &rootSigHook, &rootSigOriginal) &&
        vtable_hook(list, simqvfr_slot_RSSetViewports(), &viewportsHook, &viewportsOriginal) &&
        vtable_hook(list, simqvfr_slot_RSSetScissorRects(), &scissorsHook, &scissorsOriginal) &&
        vtable_hook(list, simqvfr_slot_OMSetRenderTargets(), &omHook, &omOriginal) &&
        vtable_hook(list, simqvfr_slot_ClearRenderTargetView(), &clearRtvHook, &clearRtvOriginal) &&
        vtable_hook(list, simqvfr_slot_ClearDepthStencilView(), &clearDsvHook, &clearDsvOriginal) &&
        vtable_hook(list, simqvfr_slot_DrawInstanced(), &drawHook, &drawOriginal) &&
        vtable_hook(list, simqvfr_slot_DrawIndexedInstanced(), &drawIndexedHook, &drawIndexedOriginal) &&
        vtable_hook(list, simqvfr_slot_ExecuteIndirect(), &indirectHook, &indirectOriginal) &&
        vtable_hook(list, simqvfr_slot_CopyResource(), &copyResourceHook, &copyResourceOriginal) &&
        vtable_hook(list, simqvfr_slot_CopyTextureRegion(), &copyRegionHook, &copyRegionOriginal) &&
        vtable_hook(list, simqvfr_slot_ResourceBarrier(), &barrierHook, &barrierOriginal) &&
        // Instance doubling: command signatures' layouts, the compute arguments our argument copy puts back,
        // and our fence after the game's submissions (the argument ring's blocks freed by it).
        vtable_hook(dev, simqvfr_slot_CreateCommandSignature(), &signatureHook, &signatureOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootSignature(), &computeRootSigHook, &computeRootSigOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootDescriptorTable(), &computeTableHook, &computeTableOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRoot32BitConstant(), &computeConst1Hook, &computeConst1Original) &&
        vtable_hook(list, simqvfr_slot_SetComputeRoot32BitConstants(), &computeConstsHook, &computeConstsOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootConstantBufferView(), &computeCbvHook, &computeCbvOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootShaderResourceView(), &computeSrvHook, &computeSrvOriginal) &&
        vtable_hook(list, simqvfr_slot_SetComputeRootUnorderedAccessView(), &computeUavHook, &computeUavOriginal);
    // Our fence after the game's submissions frees our ring slots; without it they're freed by frames counted.
    if (ok && opts.executeHook && !hook_queue(d.Get())) {
        opts.ringByFrames = true;
        log_line(
            "d3d12 multiview: the ExecuteCommandLists hook refused: our ring slots (heap tail, argument ring) freed by "
            "frames counted instead of our fence");
    }
    // Newer entries on the same objects (their methods extend the one vtable): resources, lists, the list's render
    // passes and enhanced barriers; and the pipeline library's loads.
    ComPtr<ID3D12Device4> d4;
    ComPtr<ID3D12Device8> d8;
    ComPtr<ID3D12Device10> d10;
    ComPtr<ID3D12GraphicsCommandList4> l4;
    ComPtr<ID3D12GraphicsCommandList7> l7;
    if (ok && SUCCEEDED(d.As(&d4)))
        ok = vtable_hook(*reinterpret_cast<void***>(d4.Get()), simqvfr_slot_CreateCommittedResource1(), &committed1Hook,
                         &committed1Original) &&
             vtable_hook(*reinterpret_cast<void***>(d4.Get()), simqvfr_slot_CreateCommandList1(), &createList1Hook,
                         &createList1Original);
    if (ok && SUCCEEDED(d.As(&d8)))
        ok = vtable_hook(*reinterpret_cast<void***>(d8.Get()), simqvfr_slot_CreateCommittedResource2(), &committed2Hook,
                         &committed2Original);
    if (ok && SUCCEEDED(d.As(&d10)))
        ok = vtable_hook(*reinterpret_cast<void***>(d10.Get()), simqvfr_slot_CreateCommittedResource3(),
                         &committed3Hook, &committed3Original);
    if (ok && SUCCEEDED(l.As(&l4)))
        ok = vtable_hook(*reinterpret_cast<void***>(l4.Get()), simqvfr_slot_BeginRenderPass(), &renderPassHook,
                         &renderPassOriginal) &&
             (!aa_auto() || vtable_hook(*reinterpret_cast<void***>(l4.Get()), simqvfr_slot_EndRenderPass(),
                                        &endPassHook, &endPassOriginal));
    if (ok && SUCCEEDED(l.As(&l7)))
        ok = vtable_hook(*reinterpret_cast<void***>(l7.Get()), simqvfr_slot_EnhancedBarrier(), &enhancedBarrierHook,
                         &enhancedBarrierOriginal);
    if (ok && SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib)))) {
        void** lt = *reinterpret_cast<void***>(lib.Get());
        ok = vtable_hook(lt, simqvfr_slot_LoadGraphicsPipeline(), &libGfxHook, &libGfxOriginal) &&
             vtable_hook(lt, simqvfr_slot_LoadComputePipeline(), &libComputeHook, &libComputeOriginal);
        ComPtr<ID3D12PipelineLibrary1> lib1;
        if (ok && SUCCEEDED(lib.As(&lib1)))
            ok = vtable_hook(*reinterpret_cast<void***>(lib1.Get()), simqvfr_slot_LoadPipeline(), &libStreamHook,
                             &libStreamOriginal);
    }
    if (!ok) {
        log_line(
            "d3d12 multiview: a hook refused at instance creation: off (what was hooked passes everything through)");
        failed.store(true);
        return false;
    }
    // The table census's hooks (a diagnostic run) and F1b's stages: dispatches, compute root signatures and arguments,
    // descriptor tables, root UAVs, every CBV/SRV/UAV view and heap recorded. Not for a mod that asks for neither.
    if (opts.census || opts.stages) {
        const bool tablesOk =
            vtable_hook(list, simqvfr_slot_Dispatch(), &dispatchHook, &dispatchOriginal) &&
            vtable_hook(list, simqvfr_slot_SetGraphicsRootDescriptorTable(), &gfxTableHook, &gfxTableOriginal) &&
            vtable_hook(list, simqvfr_slot_SetGraphicsRootUnorderedAccessView(), &gfxUavHook, &gfxUavOriginal) &&
            // (focus_aa's triggers: the deferred redraw's state; focus screen masks: the root CBVs and heaps set)
            // (focus culling: the vertex buffers bound, its focus draws' instances moved to ours)
            (!(aa_auto() || opts.screenMasks || focusCullMode.load() == 1) || aa_state_hooks(true)) &&
            vtable_hook(dev, simqvfr_slot_CreateConstantBufferView(), &cbvHook, &cbvOriginal) &&
            vtable_hook(dev, simqvfr_slot_CreateDescriptorHeap(), &heapHook, &heapOriginal) &&
            // (focus culling: copies into the game's culling buffers made into ours; a pass-through while it is off)
            vtable_hook(list, simqvfr_slot_CopyBufferRegion(), &copyBufferHook, &copyBufferOriginal) &&
            (!(opts.stages & kStagePost) ||
             vtable_hook(list, simqvfr_slot_ResolveSubresource(), &resolveHook, &resolveOriginal));
        recording.store(tablesOk);
        logf("d3d12 multiview: tables: %s", tablesOk
                                                ? "their hooks in (dispatches, tables, root arguments, views, heaps)"
                                                : "a hook refused: no census of tables, no F1b stage");
        if (!tablesOk) opts.stages = 0;
    }
    if (opts.stages)
        logf("d3d12 multiview: stages: post %s, per-eye %s, DLSS %s",
             opts.stages & kStagePost ? "on (full-screen and compute post made again on slice 1)" : "off",
             opts.stages & kStagePerEye ? "on (per-eye draws made again into their eye's focus view)" : "off",
             opts.stages & kStageDlss ? "on (the upscaler's inputs traced to their focus views, its focus outputs "
                                        "handed back into slice 1: the mod upscales)"
                                      : "off");
    hooksTick.store(GetTickCount64());
    hooked.store(true);
    if (!opts.secondDraw || !opts.bind || opts.census)
        logf("d3d12 multiview: switches: second draw %s, room bound %s, census %s",
             opts.secondDraw ? "on" : "OFF (A/B)", opts.bind ? "on" : "OFF (A/B)", opts.census ? "on" : "off");
    logf(
        "d3d12 multiview: on: the eye atlas (%s) gets a second slice; root CBV b%u space%u; twins on a worker (cache "
        "%ls); "
        "debug image %s; enhanced barriers %s, render passes %s on a room texture fail safe",
        opts.eyeW ? (std::to_string(2 * opts.eyeW) + "x" + std::to_string(opts.eyeH)).c_str()
                  : "2 x the eye size offered",
        opts.reg, opts.space, cache_dir().c_str(), opts.debugImage ? "on" : "off",
        l7 ? "followed" : "not in this runtime", l4 ? "followed" : "not in this runtime");
    return true;
}

// Stage 1 reaches slice 1 through views of first slice 1 where the game's shaders declare one layer: proven on WARP and
// NVIDIA. On any other adapter it stays off (logged), until proven there.
void post_adapter(ID3D12Device* d) {
    const LUID luid = d->GetAdapterLuid();
    ComPtr<IDXGIFactory4> f;
    ComPtr<IDXGIAdapter1> a;
    DXGI_ADAPTER_DESC1 desc{};
    const bool known = SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) &&
                       SUCCEEDED(f->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a))) && SUCCEEDED(a->GetDesc1(&desc));
    const bool nvidia = known && desc.VendorId == 0x10DE;
    const bool any = post.anyAdapter.load();
    if (!nvidia && !any) post.block.store(1);
    logf("d3d12 multiview: post: adapter %ls (vendor 0x%04x): stage 1 %s", known ? desc.Description : L"unknown",
         known ? desc.VendorId : 0u,
         nvidia ? "on (its slice-1 views proven on NVIDIA)"
         : any  ? "on (the tests' override: any adapter)"
                : "OFF on this adapter (its slice-1 views are proven on NVIDIA only; the focus image held, the eyes "
                  "as the game draws them)");
}

namespace {
void aa_reset_for(ID3D12Device* d);  // (focus_aa's section, below)
}  // namespace
bool session(ID3D12Device* d, ID3D12CommandQueue* q) {
    if (aa_auto() || opts.focusAa) {  // (focus_aa's objects are a device's: a new session's device makes them again)
        proj_reset_for(d);
        aa_reset_for(d);
    }
    if (opts.screenMasks) masks_reset_for(d);
    if (!hooked.load() || !d) return false;
    device = d;
    queue = q;
    if (opts.screenMasks) {  // (the indices' copy compiled here, at the session: never on a game's render thread)
        std::lock_guard<std::mutex> lock(mcap.lock);
        mask_setup();
    }
    {
        auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        DXGI_QUERY_VIDEO_MEMORY_INFO m{};
        if (memory_info(d, m))
            logf("d3d12 multiview: memory guard: at the session the process uses %llu of %llu MB (budget), guard %u%%",
                 u(m.CurrentUsage >> 20), u(m.Budget >> 20), opts.vramGuardPercent);
    }
    AcquireSRWLockExclusive(&viewLock);
    const bool heaps = view_heaps(d);
    ReleaseSRWLockExclusive(&viewLock);
    if (!heaps || !ensure_constants(d)) {
        fail_safe("our view heaps or constants buffer refused at the session");
        return false;
    }
    if (askedStages & kStagePost) post_adapter(d);
    sessionTick.store(GetTickCount64());
    if (opts.gpuProfile) {  // (a diagnostic: off unless mv12_gpu_profile=1; its line says what it does or why not)
        prof::Config c;
        c.stats = opts.gpuProfileStats;
        c.splitPhases = opts.gpuProfileSplitPhases;
        c.maskPhase = opts.gpuProfileMaskPhase && opts.screenMasks;  // (no masks: no phase without them)
        c.settleS = opts.gpuProfileSettleS;
        c.startAfterS = opts.gpuProfileStartS;
        c.phaseS = opts.gpuProfilePhaseS;
        c.cycles = opts.gpuProfileCycles;
        prof::start(d, q, c);
    }
    sessionOk.store(true, std::memory_order_release);
    logf(
        "d3d12 multiview: session: %llu room texture(s), %llu root signature(s) with our constants, %llu twin(s) so "
        "far",
        static_cast<unsigned long long>(count(kRoomTextures)), static_cast<unsigned long long>(count(kRootsAppended)),
        static_cast<unsigned long long>(count(kTwinsMade)));
    return true;
}

void fail_safe(const char* why) {
    if (failed.exchange(true)) return;
    bump(kFailSafe);
    logf(
        "d3d12 multiview: off for the rest of the session (fail-safe): %s. Lists record as the game asks from here; "
        "the room "
        "slices stay (the game's views address slice 0)",
        why ? why : "?");
}
bool active() {
    return is_active();
}

// Each second, the debug image's frame: the rectangle each eye's focus view rendered and the one the compositor places
// that image over (offset_focus_tangents, replay_compose's, from the same centres), both in the eye's tangents (left,
// right, up, down). They match when the centres and the FOV agree; a difference is the misplacement in tangents.
void log_rects() {
    Geometry g;
    if (!debug_geometry(g)) return;
    if (!g.tanKnown) {
        if (say(kSayRect, 2)) log_line("d3d12 multiview: rect: no located FOV yet (eye_tangents): rects not compared");
        return;
    }
    float drawn[2][4], placed[2][4], most = 0;
    for (int e = 0; e < 2; ++e) {
        rendered_tangents(g, e, drawn[e]);
        offset_focus_tangents(g.tan[e], g.box, g.boxY > 0 ? g.boxY : g.box, g.given[e], placed[e]);
        for (int i = 0; i < 4; ++i) most = std::max(most, std::fabs(drawn[e][i] - placed[e][i]));
    }
    logf(
        "d3d12 multiview: rect: eye 0 drawn %.4f %.4f %.4f %.4f composed %.4f %.4f %.4f %.4f; eye 1 drawn %.4f %.4f "
        "%.4f %.4f composed %.4f %.4f %.4f %.4f; most apart %.5f (tangents; centres %s %.3f %.3f / %.3f %.3f, box %.3f "
        "x "
        "%.3f)",
        drawn[0][0], drawn[0][1], drawn[0][2], drawn[0][3], placed[0][0], placed[0][1], placed[0][2], placed[0][3],
        drawn[1][0], drawn[1][1], drawn[1][2], drawn[1][3], placed[1][0], placed[1][1], placed[1][2], placed[1][3],
        most, g.offAxis ? "off axis" : "NDC", g.given[0][0], g.given[0][1], g.given[1][0], g.given[1][1], g.box,
        g.boxY > 0 ? g.boxY : g.box);
}

// All or none (DoublingMode), decided at each xrEndFrame for the lists reset from then on.
DoublingMode mode;
void doubling_frame() {
    static uint64_t lastBlockers = 0;
    const uint64_t b = blockers.load(), nb = b - lastBlockers;
    lastBlockers = b;
    const int64_t pending = std::max<int64_t>(0, stereoPending.load());
    mode.frames = doublingFrames.load();
    switch (mode.step(nb, static_cast<uint64_t>(pending), refusedDrawn.load())) {
        case DoublingMode::Step::kOn:
            doublingOn.store(true, std::memory_order_release);
            logf(
                "d3d12 multiview: doubling on: %u frame(s) in a row with every stereo draw doubleable and no twin "
                "pending: the lists reset from now on draw every stereo draw by its twin (the eyes and the focus "
                "views)",
                mode.frames);
            break;
        case DoublingMode::Step::kOff:
            doublingOn.store(false, std::memory_order_release);
            if (say(kSayMode, 32))
                logf(
                    "d3d12 multiview: doubling off: last frame %llu stereo draw(s) couldn't be doubled, %lld stereo "
                    "twin(s) pending: the lists reset from now on draw every stereo draw by the game's pipeline (eyes "
                    "intact, no focus views) until %u clean frame(s)",
                    static_cast<unsigned long long>(nb), static_cast<long long>(pending), mode.frames);
            break;
        case DoublingMode::Step::kSessionOff: {
            doublingOn.store(false, std::memory_order_release);
            std::lock_guard<std::mutex> lock(refusedLock);
            logf(
                "d3d12 multiview: doubling off for the session: %s (a stereo pipeline drawn into the room targets "
                "without a twin: its eyes would never come from the twins' set); every stereo draw is the game's",
                refusedWhy.c_str());
            break;
        }
        default:
            break;
    }
}

// The coverage gate (CoverageGate): last frame's stereo draws into the room targets doubled against those that weren't
// (a list latched off, a blocker, an ExecuteIndirect left alone): 100% by default, the focus views on only from frames
// whose every stereo draw drew them.
CoverageGate gate{1.0};
std::atomic<bool> focusOn{false};
void gate_frame() {
    static uint64_t lastMade = 0, lastAll = 0;
    const uint64_t made = doubledAll.load(), all = stereoRoomDraws.load();
    const uint64_t m = made - lastMade, w = (all - lastAll) > m ? (all - lastAll) - m : 0;
    lastMade = made;
    lastAll = all;
    const CoverageGate::Step step = gate.step(m, w);
    if (step == CoverageGate::Step::kSame) return;
    focusOn.store(step == CoverageGate::Step::kOn, std::memory_order_release);
    const ULONGLONG now = GetTickCount64(), f0 = firstFrameTick.load(), s0 = sessionTick.load();
    if (step == CoverageGate::Step::kOn)
        logf(
            "d3d12 multiview: focus views on: coverage %.2f%% (last frame %llu stereo draws doubled, %llu not), %u "
            "frames in a row at %.1f%% or more, %.1f s after the first frame (%.1f s after the session)",
            gate.last * 100, static_cast<unsigned long long>(m), static_cast<unsigned long long>(w), gate.frames,
            gate.share * 100, f0 ? (now - f0) / 1000.0 : -1.0, s0 ? (now - s0) / 1000.0 : -1.0);
    else
        logf(
            "d3d12 multiview: focus views held back: coverage %.2f%% (%llu stereo draws not doubled: doubling off, a "
            "twin pending, an ExecuteIndirect left alone); the eyes go out without focus views until it is %.1f%% "
            "again for %u frames",
            gate.last * 100, static_cast<unsigned long long>(w), gate.share * 100, gate.frames);
}

// The census's sample frames: one every kCensusEvery ms; the last one's cost logged when it ends.
void census_frame(uint64_t n) {
    static ULONGLONG lastSample = 0;
    const uint64_t was = censusFrame.load();
    if (was && was + 1 == n)
        logf(
            "d3d12 multiview: census: sample frame %llu took %.2f ms of ours (%u pass(es) scanned, %u seen before, %u "
            "skipped: %s)",
            static_cast<unsigned long long>(was), ms(censusTicks.load()), censusScanned.exchange(0),
            censusRepeats.exchange(0), censusSkipped.exchange(0),
            censusSpent.load() ? "its budget used up" : "within its budget");
    const ULONGLONG now = GetTickCount64();
    if (now - lastSample >= kCensusEvery) {
        lastSample = now;
        censusTicks.store(0);
        censusSpent.store(false);
        censusSample.fetch_add(1);
        censusFrame.store(n);  // (the frame recorded from now on: frames reads n until the next xrEndFrame)
    }
}

// The launch cost of our hooks (HookClock), at the first frame: what they took on the game's threads, and what took the
// time instead.
void log_hook_times() {
    const HookTime p = hook_time(kHookPipelines), r = hook_time(kHookRoots), res = hook_time(kHookResources),
                   v = hook_time(kHookViews), l = hook_time(kHookLists);
    const double ours = p.oursMs + r.oursMs + res.oursMs + v.oursMs + l.oursMs;
    const ULONGLONG t0 = hooksTick.load();
    const double wall = t0 ? static_cast<double>(GetTickCount64() - t0) : 0.0;
    const LaunchVerdict verdict = launch_verdict(ours, p.d3d12Ms, wall);
    const HookTime* most = &p;
    const char* mostName = "pipelines";
    for (const auto& [t, name] : {std::pair{&r, "root signatures"}, std::pair{&res, "resources"},
                                  std::pair{&v, "views"}, std::pair{&l, "command lists"}})
        if (t->oursMs > most->oursMs) most = t, mostName = name;
    std::string why;
    switch (verdict) {
        case LaunchVerdict::kOurs:
            why = std::string("ours delay it, ") + mostName + " the most";
            break;
        case LaunchVerdict::kPipelinesCompiled:
            why = "not ours: the game's pipelines compiled in D3D12 (the driver)";
            break;
        default:
            why = "not ours: the game's own loading";
            break;
    }
    logf(
        "d3d12 multiview: hooks before the first frame (%.1f s after they went in): ours at most %.0f ms on the game's "
        "threads (%s); pipelines %llu on %llu thread(s), ours %.1f ms (slowest %.2f ms), D3D12's %.0f ms; root "
        "signatures %llu, ours %.1f ms, D3D12's %.0f ms; resources %llu, ours %.1f ms, D3D12's %.0f ms; views %llu, "
        "%.1f ms with D3D12's own; command lists %llu calls, %.1f ms with D3D12's own (times summed over threads)",
        wall / 1000.0, ours, why.c_str(), static_cast<unsigned long long>(p.calls),
        static_cast<unsigned long long>(p.threads), p.oursMs, p.slowestMs, p.d3d12Ms,
        static_cast<unsigned long long>(r.calls), r.oursMs, r.d3d12Ms, static_cast<unsigned long long>(res.calls),
        res.oursMs, res.d3d12Ms, static_cast<unsigned long long>(v.calls), v.oursMs,
        static_cast<unsigned long long>(l.calls), l.oursMs);
}

// Each frame (stage 1): the slice probe's result, and whether last frame's post was whole: a pass that should have been
// doubled kept single for a passing reason (the heap tail full, a veil's state or a numthreads not known), a doubled
// pass that read an atlas-size texture outside the room (eye layout), or no doubled output the display reads as it is.
// Then the focus image is held (the eyes go out without it) until a whole frame. Its source: last frame's last doubled
// output of a display-referred format.
// The check's readback once its list has run: the focus image against the eye at the box edge and inside it, the
// tonemap input's slices; the focus image held while they disagree for 3 checks in a row.
void check_frame() {
    std::shared_ptr<Probe> p;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        p = post.check;
    }
    if (!p) return;
    bool ran = false;
    const uint64_t value = p->value.load(std::memory_order_acquire);  // (stored after fence: read first)
    if (value && p->fence) {
        ran = p->fence->GetCompletedValue() >= value;
    } else if (const int q = p->queue.load(std::memory_order_acquire);
               q >= 0 && q < static_cast<int>(DescriptorRing::kQueues)) {
        uint64_t done[DescriptorRing::kQueues];
        completed_values(done);
        ran = done[q] >= value;
    }
    if (!ran) {
        // (a readback whose list never ran, or ran on a queue we don't follow: dropped, so the next one is recorded)
        if (frames.load() > p->frame + kCheckFrames) {
            {
                std::lock_guard<std::mutex> lock(post.lock);
                if (post.check == p) post.check.reset();
            }
            post.checkDue.store(true);
            if (say(kSayCheckDrop, 16))
                logf(
                    "d3d12 multiview: check: the readback recorded at frame %llu never came back in %llu frames (its "
                    "list not submitted, or not stamped: queue %d, value %llu): dropped, the next one recorded",
                    static_cast<unsigned long long>(p->frame), static_cast<unsigned long long>(kCheckFrames),
                    p->queue.load(), static_cast<unsigned long long>(value));
        }
        return;
    }
    double sum[8] = {}, rgbSum[2][3] = {}, most[8] = {};
    uint64_t n[8] = {};
    {
        std::lock_guard<std::mutex> lock(post.lock);
        uint8_t* m = nullptr;
        if (post.checkBuf && SUCCEEDED(post.checkBuf->Map(0, nullptr, reinterpret_cast<void**>(&m)))) {
            for (uint32_t i = 0; i < post.nRegions; ++i) {
                const Post::CheckRegion& c = post.regions[i];
                float t[3];
                const uint8_t zero[16] = {};
                const uint32_t bpp = texel_rgb(c.format, zero, t);
                for (uint32_t y = 0; y < c.h; ++y)
                    for (uint32_t x = 0; x < c.w; ++x) {
                        texel_rgb(c.format, m + c.offset + uint64_t(y) * c.pitch + uint64_t(x) * bpp, t);
                        const double lum = luma(t);
                        sum[c.group] += lum;
                        most[c.group] = std::max(most[c.group], lum);
                        ++n[c.group];
                        if (c.group < 2)
                            for (int k = 0; k < 3; ++k) rgbSum[c.group][k] += t[k];
                    }
            }
            const D3D12_RANGE none{0, 0};
            post.checkBuf->Unmap(0, &none);
        }
        post.check.reset();
    }
    double mean[8];
    for (int g = 0; g < 8; ++g) mean[g] = n[g] ? sum[g] / n[g] : -1;
    double ratio = 1, ratio1 = 1;
    const bool eye1 = n[6] && n[7];
    // (the debug source is the fallback already: its check is logged, never judged)
    const bool judged = p->source != static_cast<int>(FocusFrom::kDebugFallback);
    // (each eye judged on its own data: out of range in either counts)
    uint32_t bad0 = post.checkBad, bad1 = post.checkBad;
    const bool have = n[0] && n[1];
    if (have) check_ratio(mean[0], mean[1], ratio, bad0, 3);
    if (have && eye1) check_ratio(mean[6], mean[7], ratio1, bad1, 3);
    const uint32_t bad = have ? std::max(bad0, eye1 ? bad1 : 0u) : post.checkBad;
    const bool verdict = have && bad >= 3;
    if (judged) post.checkBad = bad;
    const bool held = judged ? verdict : post.checkHold.load();
    {
        std::lock_guard<std::mutex> lock(post.lock);
        post.lastFocus = mean[0];
        post.lastEye = mean[1];
        post.lastRatio = ratio;
        post.lastCheckSource = p->source;
        ++post.checksDone;
    }
    logf(
        "d3d12 multiview: check: focus vs eye at the box edge: luma focus %.3f eye %.3f (ratio %.2f), rgb %.3f %.3f "
        "%.3f vs %.3f %.3f %.3f; inside-box mean luma %.3f vs the eye's same region %.3f (%s; focus image source: "
        "%s, recorded at frame %llu)",
        mean[0], mean[1], ratio, n[0] ? rgbSum[0][0] / n[0] : -1, n[0] ? rgbSum[0][1] / n[0] : -1,
        n[0] ? rgbSum[0][2] / n[0] : -1, n[1] ? rgbSum[1][0] / n[1] : -1, n[1] ? rgbSum[1][1] / n[1] : -1,
        n[1] ? rgbSum[1][2] / n[1] : -1, mean[2], mean[3],
        !judged ? "not judged: the debug source"
        : bad   ? "out of 0.9-1.1"
                : "in range",
        focus_from_name(static_cast<FocusFrom>(p->source < 0 ? 0 : p->source)),
        static_cast<unsigned long long>(p->frame));
    if (eye1)
        logf(
            "d3d12 multiview: check: eye 1 (right) at its box edge: luma focus %.3f eye %.3f (ratio %.2f, %s); left "
            "vs right focus %.3f vs %.3f, eye %.3f vs %.3f",
            mean[6], mean[7], ratio1, ratio1 >= 0.9 && ratio1 <= 1.1 ? "in range" : "out of 0.9-1.1", mean[0], mean[6],
            mean[1], mean[7]);
    else
        check_skip("eye 1's box edge: the submitted image holds view 0 only (eye 1 not compared)");
    if (n[4]) {
        const bool changed = mean[4] != post.lastInMean || most[4] != post.lastInMax;
        logf(
            "d3d12 multiview: check: tonemap input slice 1: mean %.4f, max %.4f, changed since last check: %s; slice 0 "
            "same region mean %.4f",
            mean[4], most[4],
            post.lastInMean < 0 ? "first check"
            : changed           ? "yes"
                                : "no",
            mean[5]);
        post.lastInMean = mean[4];
        post.lastInMax = most[4];
    }
    if (post.checkHold.exchange(held) != held) {
        if (held)
            logf(
                "d3d12 multiview: check: THE FOCUS IMAGE DOESN'T MATCH THE EYE: luma ratio %.2f outside 0.9-1.1 for %u "
                "checks in a row (stale, dark or encoded differently): the focus image held (the periphery alone "
                "once it has held for the source hold), until it matches",
                ratio, post.checkBad);
        else
            logf("d3d12 multiview: check: the focus image matches the eye again (ratio %.2f): shown", ratio);
    }
}

// This frame's stale reads (not filled) judged by the pass graph: the count that feeds the final pass's image (with no
// final pass seen in this frame or the last, every one, as before), `path` the first one's route from it. Each change
// of the first path, and of whether some were off the path, logged.
std::string node_text(const void* x) {
    if (x == final_root()) return "the final pass";
    Room room{};
    char t[64];
    if (room_of(static_cast<ID3D12Resource*>(const_cast<void*>(x)), &room))
        std::snprintf(t, sizeof(t), "room %p (fmt %d)", x, static_cast<int>(room.format));
    else
        std::snprintf(t, sizeof(t), "%p (not a room texture)", x);
    return t;
}
uint32_t judge_stale(std::string& path) {
    uint32_t on = 0, off = 0;
    std::string offText;
    std::vector<const void*> p;
    AcquireSRWLockExclusive(&graphLock);
    const bool rooted = graph.rooted();
    for (const PassGraph::Stale& st : graph.stale) {
        if (!rooted || graph.feeds(st, p)) {
            if (!on++) {
                if (!rooted) {
                    path = "no final pass seen: every stale read holds, " + node_text(st.room) + " read by pipeline " +
                           pipeline_text(st.reader);
                } else {
                    for (size_t i = 0; i < p.size(); ++i)
                        path += (i ? (i + 1 == p.size() ? " read stale by pipeline " + pipeline_text(st.reader) + ": "
                                                        : std::string(" <- "))
                                   : std::string()) +
                                node_text(p[i]);
                }
            }
        } else if (!off++) {
            offText = node_text(st.room) + " read by pipeline " + pipeline_text(st.reader) + " writing " +
                      (st.nOuts ? node_text(st.outs[0]) : std::string("nothing seen"));
        }
    }
    graph.next_frame();
    ReleaseSRWLockExclusive(&graphLock);
    static std::string pathSaid;
    static bool offWas = false;
    static uint32_t pathSaidN = 0, offSaidN = 0;
    if (!on) pathSaid.clear();
    if (on && path != pathSaid && pathSaidN < 32) {
        ++pathSaidN;
        pathSaid = path;
        logf("d3d12 multiview: post: stale read on the final pass's path (the focus image held): %s", path.c_str());
    }
    if ((off > 0) != offWas && offSaidN < 32) {
        ++offSaidN;
        offWas = off > 0;
        if (off)
            logf(
                "d3d12 multiview: post: %u stale read(s) off the final pass's path: not held (its passes' outputs "
                "don't reach the final pass this frame or last; first: %s)",
                off, offText.c_str());
        else
            log_line("d3d12 multiview: post: no stale read off the final pass's path now");
    }
    return on;
}

void post_frame() {
    probe_frame();
    if (opts.check) {
        check_frame();
        const uint64_t now = GetTickCount64();
        if (now - post.checkTick >= 5000) {
            post.checkTick = now;
            post.checkDue.store(true);
        }
    }
    uint32_t tr[kTransients], kept = 0;
    for (int i = 0; i < kTransients; ++i) kept += tr[i] = post.transient[i].exchange(0);
    const uint32_t atlas = post.atlasOther.exchange(0), doubled = post.doubled.exchange(0);
    ID3D12Resource* last = post.lastOutput.exchange(nullptr);
    const uint32_t finals = post.finalThis.exchange(0);
    const bool noDisplay = doubled && !last && !finals;
    // (a pass read a room whose slice 1 was stale and couldn't be filled: held if that pass feeds the final pass's
    // image (judge_stale; the chain on only); the check's verdict holds it as a stale read does)
    post.stale.exchange(0);
    std::string stalePath;
    const uint32_t stale = judge_stale(stalePath);
    const bool checkHeld = post.checkHold.load(std::memory_order_relaxed);
    const bool hold = kept || atlas || noDisplay || stale || checkHeld;
    AcquireSRWLockExclusive(&post.singleLock);
    const Post::Single single = post.single;
    post.single = {};
    ReleaseSRWLockExclusive(&post.singleLock);
    if (hold) bump(kPostHeld);
    const bool heldChanged = post.held.exchange(hold) != hold;
    if (heldChanged) post.checkDue.store(true);  // (a phase change: checked now)
    if (heldChanged) {  // (each held transition: the pass lines logged again, so the log shows the passes of each phase)
        AcquireSRWLockExclusive(&post.sayLock);
        post.said.clear();
        ReleaseSRWLockExclusive(&post.sayLock);
    }
    if (heldChanged && say(kSayHold, 48)) {
        if (hold) {
            std::string why;
            for (int i = 0; i < kTransients; ++i)
                if (tr[i]) why += (why.empty() ? "" : ", ") + std::to_string(tr[i]) + " " + kTransientNames[i];
            // (the pass that should have made the display output: the one kept single that writes the final pass's
            // input, else the last kept single that read the room)
            std::string pass = "no pass that read the room was kept single";
            if (single.pso) {
                std::pair<uint64_t, uint64_t> h{};
                AcquireSRWLockShared(&vsHashLock);
                if (const auto it = vsHashes.find(single.pso); it != vsHashes.end()) h = it->second;
                ReleaseSRWLockShared(&vsHashLock);
                char text[512];
                std::snprintf(text, sizeof(text), "%s%s %p %016llx %016llx into %p (fmt %d%s) kept single: %s",
                              single.feedsFinal ? "the writer of the final pass's input: " : "",
                              single.dispatch ? "dispatch" : "full-screen draw", static_cast<void*>(single.pso),
                              static_cast<unsigned long long>(h.first), static_cast<unsigned long long>(h.second),
                              static_cast<void*>(single.output), static_cast<int>(single.format),
                              display_referred(single.format) ? ", a display format" : ", not a display format",
                              single.why ? single.why : "?");
                pass = text;
            }
            logf(
                "d3d12 multiview: post: focus image held: last frame %u pass(es) kept single for a passing reason "
                "(%s), %u doubled pass(es) read an atlas-size texture outside the room, %u read(s) of a room whose "
                "slice 1 is stale on the final pass's path (the chain lines say which; path: %s), the luma check %s, "
                "%s; the display output's pass: %s",
                kept, why.empty() ? "none" : why.c_str(), atlas, stale, stalePath.empty() ? "none" : stalePath.c_str(),
                checkHeld ? "holds it (THE FOCUS IMAGE DOESN'T MATCH THE EYE: its lines above)" : "doesn't hold it",
                noDisplay ? "no doubled output in a display format (only HDR intermediates)"
                          : "a display-format output doubled",
                pass.c_str());
        } else {
            log_line("d3d12 multiview: post: focus image shown again: last frame's post whole");
        }
    }
    // The shown source (SourceGate): this frame's candidate must hold for the hold (2 s) before it is shown or let go:
    // a frame between two final passes, a passing hold, a phase that comes and goes never flips it; no source for the
    // hold shows the periphery alone. Never the debug source (the debug mode's only).
    post.framesSinceFinal = finals ? 0 : std::min(post.framesSinceFinal + 1, UINT32_MAX / 2);
    const FocusFrom candidate = source_candidate(post.framesSinceFinal, opts.postChain && last != nullptr, hold);
    ++(candidate == FocusFrom::kFinalPass ? post.secondWith : post.secondWithout);
    const auto before = static_cast<FocusFrom>(post.from.load());
    const ULONGLONG nowMs = GetTickCount64();
    if (source_step(post.gate, candidate, nowMs, sourceHoldMs.load(std::memory_order_relaxed))) {
        const FocusFrom now = post.gate.shown;
        post.from.store(static_cast<int>(now));
        post.checkDue.store(true);
        if (say(kSayFrom, 64))  // (each change, up to 64)
            logf("d3d12 multiview: post: focus image source: %s (was %s): its condition held %.1f s (hold %.1f s)%s",
                 focus_from_name(now), focus_from_name(before), (nowMs - post.gate.since) / 1000.0,
                 sourceHoldMs.load() / 1000.0,
                 now == FocusFrom::kNone ? ": the periphery alone until a source holds again" : "");
    }
    if (finals) {  // (the image submitted to OpenXR: later than any room output, which then isn't copied)
        post.finalSource.store(nullptr);
        // (each image of the swap chain named once: the chain cycles its images every frame)
        static SeenOnce<const void*, 8> imagesSaid;
        if (ID3D12Resource* img = post.finalImage.exchange(nullptr); img && imagesSaid.first(img)) {
            logf("d3d12 multiview: post: the focus image from the final pass into the submitted image %p", img);
        }
    } else if (last && !opts.debugImage && last != post.finalSource.exchange(last)) {
        Room room;
        const bool known = room_of(last, &room);
        logf(
            "d3d12 multiview: post: the focus image from %p's slice 1 (fmt %d%s): the last doubled pass's output in a "
            "display format",
            static_cast<void*>(last), known ? static_cast<int>(room.format) : -1,
            known && room.samples > 1 ? ", multisampled: not copied" : "");
    }
}

// Our video memory by kind: the rooms' second slices (live), the textures and tail made through the guard (focus AA's
// net of those let go; the others as made); the mod's DLSS features and FSR's contexts aren't the core's to see.
std::string vram_footprint() {
    auto mb = [](uint64_t v) { return std::to_string((v + (1 << 19)) >> 20); };
    std::string t = "ours: rooms' second slices " + mb(roomSliceBytes.load()) + " MB (" +
                    std::to_string(roomsLive.load()) + " rooms, " + mb(roomBytes.load()) + " MB both slices)";
    for (uint32_t w = 0; w <= kVramCull; ++w) {
        if (w == kVramRoom || !vramMade[w].load()) continue;
        t += std::string(", ") + kVramNames[w] + (w == kVramAa ? " " : " (made) ") + mb(vramMade[w].load()) + " MB";
    }
    return t + "; not counted: the mod's DLSS features, FSR's contexts";
}

// Each frame: the guard over time (VramGuard): past the guard only blocks new things of ours (vram_room_for); over the
// OS's budget itself for 0.5 s sheds (nothing new of ours, focus culling's buffers let go: culling off, the focus views
// drawn from the eyes' culling; the focus views stay on), restored under its lower mark for 10 s; a dip of a frame
// changes nothing. The rooms stay (they can't be shrunk live).
void vram_frame() {
    const uint32_t pct = opts.vramGuardPercent;
    if (!device) return;
    auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    DXGI_QUERY_VIDEO_MEMORY_INFO m{};
    if (!memory_info(device.Get(), m)) return;
    bool osOver = false;
    if (budgetEvent && WaitForSingleObject(budgetEvent, 0) == WAIT_OBJECT_0) {
        osOver = m.Budget && m.CurrentUsage > m.Budget;
        if (say(kSayBudget, 8))
            logf("d3d12 multiview: memory: the OS changed the process's budget to %llu MB (it uses %llu MB)%s",
                 u(m.Budget >> 20), u(m.CurrentUsage >> 20), osOver ? ": over it" : "");
    }
    vramGuard.percent = pct;
    vramGuard.underMs = vramRestoreMs;
    const VramGuard::Step step =
        vramGuard.step(static_cast<double>(GetTickCount64()), m.CurrentUsage, m.Budget, osOver);
    if (step == VramGuard::kShed) {
        vramOver.store(true, std::memory_order_release);
        const uint64_t culled = cull_shed(true);
        logf(
            "d3d12 multiview: memory: over the OS's budget for %.1f s (%llu of %llu MB): SHEDDING: nothing new of "
            "ours made; let go: focus culling's buffers %llu MB (culling off: the focus views drawn from the eyes' "
            "culling); the focus views stay on; restored under %llu MB for %.1f s%s; %s",
            vramGuard.osMs / 1000, u(m.CurrentUsage >> 20), u(m.Budget >> 20), u((culled + (1 << 19)) >> 20),
            u(vramGuard.lower(m.Budget) >> 20), vramGuard.underMs / 1000,
            vramGuard.flapping ? " (FLAPPING: this shed makes 3 in a minute, restore held off 30 s more)" : "",
            vram_footprint().c_str());
    } else if (step == VramGuard::kRestore) {
        vramOver.store(false, std::memory_order_release);
        cull_shed(false);
        logf(
            "d3d12 multiview: memory: under %llu MB for %.1f s (%llu of %llu MB): RESTORED: new things of ours made "
            "again; focus culling's buffers made again from its next culling",
            u(vramGuard.lower(m.Budget) >> 20), vramGuard.underMs / 1000, u(m.CurrentUsage >> 20), u(m.Budget >> 20));
    }
}

void frame(const Geometry& g) {
    if (opts.focusAa) proj_read(g);
    if (aa_auto()) release_held(false);  // (the captures of our deferred lists that finished)
    const uint64_t n = frames.fetch_add(1) + 1;
    if (n == 1) {
        size_t queued;
        {
            std::lock_guard<std::mutex> lock(jobMutex);
            queued = jobs.size();
        }
        jobWake.notify_all();  // (twinsEarly off: the worker compiles from the first frame on)
        poolBusyAtFirstFrame.store(poolBusy.load());
        const ULONGLONG t0 = sessionTick.load();
        logf(
            "d3d12 multiview: first frame %.1f s after the session; %zu twin(s) still queued, %llu made so far (our "
            "threads busy %.1f s before it); the game's pipeline library: %llu found, %llu not (compiled by the game), "
            "%llu pipelines made, "
            "%llu "
            "with a cached blob of the game's (%llu refused); second slices %s, root append %s",
            t0 ? (GetTickCount64() - t0) / 1000.0 : -1.0, queued, static_cast<unsigned long long>(count(kTwinsMade)),
            ms(poolBusy.load()) / 1000.0, static_cast<unsigned long long>(count(kLibraryHits)),
            static_cast<unsigned long long>(count(kLibraryMisses)),
            static_cast<unsigned long long>(count(kPipelinesMade)),
            static_cast<unsigned long long>(count(kCachedGiven)),
            static_cast<unsigned long long>(count(kCachedRefused)), opts.rooms ? "on" : "OFF",
            opts.root ? "on" : "OFF");
        firstFrameTick.store(GetTickCount64());
        log_hook_times();
    }
    doubling_frame();
    gate_frame();
    if (prof::on()) {
        prof::Extras e;
        e.doubled = count(kDoubledDraws);
        e.doubledIndirect = count(kDoubledIndirect);
        e.perEye = count(kPerEyeDoubled);
        e.focusOn = focusOn.load(std::memory_order_acquire);
        prof::frame(e, GetTickCount64());
    }
    vram_frame();
    if (focusCullMode.load(std::memory_order_relaxed) == 1) {  // (focus culling: its samples that ran, idle setups)
        cull_read(false);
        cull_prune();
    }
    if (opts.census) census_frame(n);
    if (pendingCount.load(std::memory_order_relaxed)) {  // (stage 3: a hand-back the game never moved: dropped)
        std::lock_guard<std::mutex> lock(handLock);
        const size_t before = pendingHands.size();
        pendingHands.erase(std::remove_if(pendingHands.begin(), pendingHands.end(),
                                          [&](const HandBack& h) { return h.frame + 2 < n; }),
                           pendingHands.end());
        if (const size_t gone = before - pendingHands.size()) {
            bump(kHandBacksDropped, gone);
            if (say(kSayHandBack, 8))
                logf(
                    "d3d12 multiview: dlss: %zu focus output(s) dropped: the game didn't move its output into a room "
                    "texture within two frames",
                    gone);
        }
        pendingCount.store(static_cast<uint32_t>(pendingHands.size()));
    }
    if (opts.stages & kStagePost) post_frame();
    {  // the debug source for the frames from now on: last frame's most drawn first render target
        AcquireSRWLockExclusive(&tallyLock);
        ID3D12Resource* best = nullptr;  // the most colour-like format, then the most focus passes
        uint64_t most = 0;
        int rank = 0;
        for (const auto& [r, k] : tallies) {
            Room room;
            if (!room_of(r, &room)) continue;
            const int rk = colour_rank(room.format);
            if (rk > rank || (rk == rank && k > most)) {
                rank = rk;
                most = k;
                best = r;
            }
        }
        talliesLast.swap(tallies);
        tallies.clear();
        ReleaseSRWLockExclusive(&tallyLock);
        if (best) debugSource.store(best);
    }
    {  // what the debug compose let go 16 frames ago
        std::lock_guard<std::mutex> lock(debug.graveLock);
        debug.grave.erase(
            std::remove_if(debug.grave.begin(), debug.grave.end(), [&](const auto& e) { return e.first <= n; }),
            debug.grave.end());
    }
    std::string why;
    if (!geometry_usable(g, 1.0, 0.0, &why) || !g.focusW || !g.focusH) {
        if (say(kSayGeometry, 4))
            logf("d3d12 multiview: a frame's focus geometry ignored (%s): the last one stays",
                 why.empty() ? "no focus size" : why.c_str());
        return;
    }
    if (!constantsMapped) return;
    const uint32_t next = (frameSlot.load() + 1) % kFrames;
    uint32_t maskValues[32];
    const uint64_t maskBits = masks_frame(next, maskValues);  // (focus screen masks: the slots resolved, their tables)
    float rows[kRows * 4];
    const float eyeMips = mipEyes.load(std::memory_order_relaxed);
    for (int focus = 0; focus < 2; ++focus) {
        remap_rows(g, focus != 0, rows);
        periphery_mip_rows(rows, eyeMips, 0.0f);  // (row 6.y, z: the twins' per-view mip bias)
        if (focus) {                              // (the flag-0 constants: none, the eye masks)
            std::memcpy(constantsMapped + (next * kViewsPerFrame + kRowFocusNoMasks) * kCbvBytes, rows, sizeof(rows));
            mask_bits(rows, maskBits, maskValues);
        }
        std::memcpy(constantsMapped + (next * kViewsPerFrame + focus) * kCbvBytes, rows, sizeof(rows));
    }
    for (int e = 0; e < 2; ++e) {
        per_eye_rows(g, e, rows);  // (4, 5: as these, no slot resolved: the eye masks)
        std::memcpy(constantsMapped + (next * kViewsPerFrame + 4 + e) * kCbvBytes, rows, sizeof(rows));
        for (uint32_t u = 0; u < (1u << kMaskUnmappedPlaces); ++u) {  // (a producer's eye-resolution bindings)
            std::memcpy(&rows[31], &u, sizeof(u));
            std::memcpy(constantsMapped + (next * kViewsPerFrame + 6 + e * (1u << kMaskUnmappedPlaces) + u) * kCbvBytes,
                        rows, sizeof(rows));
        }
        rows[31] = 0;
        mask_bits(rows, maskBits, maskValues);
        std::memcpy(constantsMapped + (next * kViewsPerFrame + 2 + e) * kCbvBytes, rows, sizeof(rows));
    }
    AcquireSRWLockExclusive(&geometryLock);
    const bool changed = geometry.focusW != g.focusW || geometry.focusH != g.focusH || geometry.capped != g.capped;
    geometry = g;
    slotGeometry[next] = g;
    ReleaseSRWLockExclusive(&geometryLock);
    frameSlot.store(next, std::memory_order_release);
    geometryKnown.store(true, std::memory_order_release);
    if (changed)
        logf("d3d12 multiview: focus views %ux%u each in slice 1 (box %.0f%% x %.0f%% of the eye%s)", g.focusW,
             g.focusH, g.box * 100, (g.boxY > 0 ? g.boxY : g.box) * 100,
             g.capped ? "; the asked density didn't fit the room: scaled down to fit" : "");
    if (n == 300 && is_active() && !count(kRoomTextures))
        logf(
            "d3d12 multiview: no texture matched the eye atlas (%ux%u, a render target or depth, one layer, made by "
            "the game) in "
            "300 frames: no focus views (an in-game upscaler below native renders smaller)",
            2 * g.eyeW, g.eyeH);
    static uint64_t last[kCounts] = {};
    static ULONGLONG lastTick = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - lastTick >= 1000) {
        lastTick = now;
        log_rects();
        cull_second();
        uint64_t c[kCounts];
        for (uint32_t i = 0; i < kCounts; ++i) {
            const uint64_t v = count(static_cast<Count>(i));
            c[i] = v - last[i];
            last[i] = v;
        }
        auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        logf(
            "d3d12 multiview: last second: %llu stereo pass(es), %llu draws + %llu indirect doubled, %llu stereo "
            "draws without a "
            "twin yet, %llu per-eye draws into room targets (eye only), %llu slice-1 clears, %llu barriers mirrored, "
            "%llu narrowed "
            "copies; in all: %llu room textures (%llu released), %llu root signatures appended (%llu refused), twins "
            "%llu made "
            "(%llu from cache) %llu refused %llu let go, %llu view(s) left single (slots full); debug copies %llu%s",
            u(c[kStereoPasses]), u(c[kDoubledDraws]), u(c[kDoubledIndirect]), u(c[kStereoDrawsNoTwin]),
            u(c[kPerEyeDraws]), u(c[kSliceClears]), u(c[kBarriersMirrored]), u(c[kCopiesNarrowed]),
            u(count(kRoomTextures)), u(count(kRoomsDropped)), u(count(kRootsAppended)), u(count(kRootsRefused)),
            u(count(kTwinsMade)), u(count(kTwinsFromCache)), u(count(kTwinsRefused)), u(count(kTwinsDropped)),
            u(count(kViewSlotsFull)), u(debug.copies.load()), failed.load() ? "; OFF (fail-safe)" : "");
        logf(
            "d3d12 multiview: last second: stereo-pass draws without a focus pass: %llu not a stereo vertex shader, "
            "%llu root "
            "signature refused, %llu pipeline never seen made, %llu twin pending, %llu twin refused; pipelines: %llu "
            "library "
            "loads found, %llu not, %llu made; twins queued %zu",
            u(c[kNoTwinNotStereoVs]), u(c[kNoTwinRootRefused]), u(c[kNoTwinNeverSeen]), u(c[kNoTwinPending]),
            u(c[kNoTwinRefused]), u(c[kLibraryHits]), u(c[kLibraryMisses]), u(c[kPipelinesMade]), queue_length());
        {  // instance doubling: what was doubled, what was left as the game made it and why
            static uint64_t lastLeft[4] = {}, lastEi[kEiLefts] = {}, lastBytes = 0, lastBlock = 0, lastMixed = 0,
                            lastWaits = 0, lastWaitTicks = 0, lastBarriers = 0;
            uint64_t left[4], ei[kEiLefts];
            for (int i = 0; i < 4; ++i) left[i] = leftAlone[i].load() - lastLeft[i], lastLeft[i] += left[i];
            for (int i = 0; i < kEiLefts; ++i) ei[i] = eiLeft[i].load() - lastEi[i], lastEi[i] += ei[i];
            auto delta = [](const std::atomic<uint64_t>& a, uint64_t& last) {
                const uint64_t v = a.load(), d = v - last;
                last = v;
                return d;
            };
            const uint64_t bytes = delta(argBytes, lastBytes), block = delta(blockers, lastBlock),
                           mixed = delta(mixedDraws, lastMixed), waits = delta(twinWaits, lastWaits),
                           waitTicks = delta(twinWaitTicks, lastWaitTicks), bars = delta(argBarriers, lastBarriers);
            uint32_t ringBusy = 0;
            if (argRing.ready.load(std::memory_order_acquire)) {
                uint64_t done[DescriptorRing::kQueues];
                completed_values(done);
                std::lock_guard<std::mutex> lock(argRing.ring->ringLock);
                ringBusy = argRing.ring->ring.busy(done);
            }
            static uint64_t lastBy[kBlockCauses] = {};
            std::string byCause;
            for (int i = 0; i < kBlockCauses; ++i) {
                const uint64_t d = delta(blockedBy[i], lastBy[i]);
                if (d) byCause += (byCause.empty() ? "" : ", ") + std::to_string(d) + " " + kBlockNames[i];
            }
            logf(
                "d3d12 multiview: doubling %s: last second %llu draws + %llu ExecuteIndirect doubled (%llu B of "
                "arguments copied, %llu barriers of ours; ring %u of %u blocks in flight); %llu blocker(s), %llu "
                "drawn mixed in a doubling list, %llu wait(s) for a twin (%.1f ms); left as the game made them: %llu "
                "targets not all rooms, %llu second draw off, %llu too many instances, ExecuteIndirect %llu signature "
                "not seen, %llu no draw argument, %llu past our limits, %llu ring full, %llu no ring, %llu write "
                "state; in all: twins refused %llu, pending %lld, twins whose per-instance step rates were doubled "
                "%llu; blockers by cause: %s",
                mode.sessionOff     ? "OFF for the session"
                : doublingOn.load() ? "on"
                                    : "off",
                u(c[kDoubledDraws]), u(c[kDoubledIndirect]), u(bytes), u(bars), ringBusy, kArgBlocks, u(block),
                u(mixed), u(waits), ms(waitTicks), u(left[static_cast<int>(DoubleVerdict::kTargetsNotRooms)]),
                u(left[static_cast<int>(DoubleVerdict::kSwitchOff)]),
                u(left[static_cast<int>(DoubleVerdict::kTooManyInstances)]), u(ei[kEiNoSignature]), u(ei[kEiNotDraw]),
                u(ei[kEiTooBig]), u(ei[kEiRingFull]), u(ei[kEiNoRing]), u(ei[kEiState]), u(count(kTwinsRefused)),
                static_cast<long long>(stereoPending.load()), u(stepRatesDoubled.load()),
                byCause.empty() ? "none" : byCause.c_str());
            // The argument copy's own GPU work: how many dispatches and barriers of ours the doubled ExecuteIndirects
            // cost (batched: one dispatch a run), and why runs ended.
            static uint64_t lastDispatches = 0, lastBatches = 0, lastCuts[kEiCuts] = {}, lastEis = 0;
            const uint64_t eis = c[kDoubledIndirect], dispatches = delta(argDispatches, lastDispatches),
                           batches = delta(argBatches, lastBatches);
            uint64_t cuts[kEiCuts];
            for (int i = 0; i < kEiCuts; ++i) cuts[i] = delta(argCuts[i], lastCuts[i]);
            if (eis || dispatches || lastEis)
                logf(
                    "d3d12 multiview: ExecuteIndirect copies: last second %llu doubled, %llu batch(es), %llu "
                    "dispatch(es) and %llu barrier(s) of ours (%s); runs ended by %llu barrier, %llu copy or "
                    "dispatch, %llu ExecuteIndirect not doubled, %llu other buffers, %llu full",
                    u(eis), u(batches), u(dispatches), u(bars),
                    opts.eiBatch ? "batched, ace_multiview_ei_batch=1" : "one copy each, ace_multiview_ei_batch=0",
                    u(cuts[kEiCutBarrier]), u(cuts[kEiCutWrite]), u(cuts[kEiCutOtherEi]), u(cuts[kEiCutBuffers]),
                    u(cuts[kEiCutFull]));
            lastEis = eis;
        }
        if (opts.debugImage) {
            uint64_t skip[4];
            for (int i = 0; i < 4; ++i) skip[i] = debugSkipped[i].exchange(0);
            logf(
                "d3d12 multiview: debug: last second %llu pass(es) copied from %p; skipped %llu (another first render "
                "target "
                "than the source), %llu (multisampled), %llu (no geometry yet), %llu (off or failed safe)",
                u(c[kDebugPassesEnded]), static_cast<void*>(debugSource.load()), u(skip[kSkipNotSource]),
                u(skip[kSkipMsaa]), u(skip[kSkipGeometry]), u(skip[kSkipOff]));
        }
        if (opts.stages & kStagePost)
            logf(
                "d3d12 multiview: post: last second %llu full-screen draws + %llu dispatches made again on slice 1, "
                "%llu passes into room textures kept single, %llu veils resampled, %llu left single (heap tail full), "
                "%llu final-output copies",
                u(c[kPostDraws]), u(c[kPostDispatches]), u(c[kPostSingle]), u(c[kVeilsResampled]), u(c[kPostRingFull]),
                u(c[kFinalCopies]));
        if ((opts.stages & kStagePost) && !opts.debugImage) {
            Room sr{};
            ID3D12Resource* scene = post.sceneRoom.load();
            const bool sk = scene && room_of(scene, &sr);
            logf(
                "d3d12 multiview: post: last second focus image source %s; frames with the final pass drawn again "
                "(or within 2 frames of one) %u, without %u; scene colour %p (fmt %d, %u sample(s), %s), %llu "
                "copies of its slice 1 in all",
                focus_from_name(static_cast<FocusFrom>(post.from.load())), post.secondWith, post.secondWithout,
                static_cast<void*>(scene), sk ? static_cast<int>(sr.format) : -1, sk ? sr.samples : 0,
                opts.postChain              ? "unused: the post chain on"
                : post.sceneHow.load() == 1 ? "by the final pass's input lineage"
                : post.sceneHow.load() == 2 ? "fallback: most colour-like, most drawn"
                                            : "none",
                u(post.sceneCopies.load()));
            post.secondWith = post.secondWithout = 0;
        }
        if (opts.stages & kStagePost) {
            std::string tails;
            uint64_t done[DescriptorRing::kQueues];
            completed_values(done);
            AcquireSRWLockShared(&descRecordLock);
            for (const auto& h : recHeaps)
                if (h->tail) {
                    std::lock_guard<std::mutex> lock(h->ringLock);
                    tails += (tails.empty() ? "" : ", ") + std::to_string(h->ring.busy(done)) + " of " +
                             std::to_string(h->tail);
                }
            ReleaseSRWLockShared(&descRecordLock);
            logf(
                "d3d12 multiview: post: last second heap tail slots in flight %s; %llu frame(s) with the focus image "
                "held (post not whole); slice probes %llu read, %llu failed%s; %llu veil texture(s) made, %llu retired",
                tails.empty() ? "none (no grown heap)" : tails.c_str(), u(c[kPostHeld]), u(c[kSliceProbes]),
                u(c[kSliceProbeFails]),
                post.block.load() == 1   ? "; stage 1 OFF (not an NVIDIA adapter)"
                : post.block.load() == 2 ? "; stage 1 OFF (a slice probe failed)"
                                         : "",
                u(c[kVeilsMade]), u(c[kVeilsRetired]));
            static uint64_t lastViews = 0, lastViewTicks = 0, lastBarriers = 0, lastBarrierTicks = 0;
            const uint64_t v = recViews.load(), vt = recViewTicks.load(), b = recBarriers.load(),
                           bt = recBarrierTicks.load();
            logf(
                "d3d12 multiview: recording: last second %llu view(s) recorded (%.2f ms), %llu barrier(s) noted in "
                "their list's states (%.2f ms) on the game's threads",
                u(v - lastViews), ms(vt - lastViewTicks), u(b - lastBarriers), ms(bt - lastBarrierTicks));
            lastViews = v, lastViewTicks = vt, lastBarriers = b, lastBarrierTicks = bt;
        }
        AcquireSRWLockShared(&memoryLock);
        const ComPtr<IDXGIAdapter3> adapter = memoryAdapter;
        ReleaseSRWLockShared(&memoryLock);
        if (adapter) {  // (memory pressure: the rooms' second slices are VRAM the game didn't ask for)
            DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
            adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
            adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
            const uint32_t pct = opts.vramGuardPercent;
            logf(
                "d3d12 multiview: memory: the process uses %llu of %llu MB of video memory (budget), %llu MB "
                "shared; room textures %llu MB (both slices: about half of it ours); %s; %llu thing(s) of ours left "
                "out by it",
                u(local.CurrentUsage >> 20), u(local.Budget >> 20), u(shared.CurrentUsage >> 20),
                u(roomBytes.load() >> 20),
                !pct ? "guard OFF"
                     : ("headroom to the guard (" + std::to_string(pct) + "%) " +
                        std::to_string((static_cast<int64_t>(vram_guard_bytes(local.Budget, pct)) -
                                        static_cast<int64_t>(local.CurrentUsage)) /
                                       (1 << 20)) +
                        " MB" +
                        (vramOver.load()
                             ? " (SHEDDING: nothing new of ours, optional buffers let go, until under the lower mark)"
                             : ""))
                           .c_str(),
                u(vramRefused.load()));
            static uint32_t memorySeconds = 0;
            if (memorySeconds++ % 10 == 0) logf("d3d12 multiview: memory: %s", vram_footprint().c_str());
        }
        if (opts.validate) {
            static uint64_t lastChecked = 0, lastRefused = 0, lastTicks = 0;
            const uint64_t ch = validated.load(), rf = validateRefused.load(), vt = validateTicks.load();
            logf(
                "d3d12 multiview: validate: last second %llu call(s) of ours checked (%.3f ms), %llu refused (%llu in "
                "all)",
                u(ch - lastChecked), ms(vt - lastTicks), u(rf - lastRefused), u(rf));
            lastChecked = ch, lastRefused = rf, lastTicks = vt;
        }
        if (opts.stages & kStageDlss)
            logf(
                "d3d12 multiview: dlss: last second %llu upscaler inputs traced to their room texture, %llu focus "
                "views copied out, %llu focus outputs put into slice 1 (%llu read in place of the game's output by "
                "the pass made again), %llu dropped",
                u(c[kFocusSources]), u(c[kFocusCopies]), u(c[kHandBacks]), u(c[kHandsRead]), u(c[kHandBacksDropped]));
        if (aa_auto()) aa_sites_log();
        if (opts.stages & kStagePerEye)
            logf(
                "d3d12 multiview: per eye: last second %llu per-eye draws made again into their focus view, %llu "
                "waiting for (or refused) their per-eye twin, %llu kept eye only (a UAV written); %llu per-eye twins "
                "in all, %zu KB of pipelines kept",
                u(c[kPerEyeDoubled]), u(c[kPerEyeWaiting]), u(c[kPerEyeUavKept]), u(count(kPerEyeTwins)),
                perEyeBytes.load() >> 10);
        if (opts.census) {
            census_log();
            room_census_log();
            table_census_log();
            copy_census_log();
        }
    }
}

bool debug_image(ID3D12Resource*& image, D3D12_RESOURCE_STATES& state) {
    const bool fallback = post_fallback();  // (the debug mode's view; never the post path's)
    const bool fromFinal =
        !opts.debugImage && (opts.stages & kStagePost) && !fallback;  // the game's final output, not the debug view
    if ((!opts.debugImage && !fromFinal && !fallback) || !device || !queue || !debug.copies.load() || !is_active())
        return false;
    // (no copy for over two frames: the source stopped, e.g. a menu without the passes: the eyes alone, never an old
    // focus image)
    // (the post path: only a source shown by the gate; a passing hold within it is the gate's, the chain off)
    const bool stale = frames.load() > debug.copyFrame.load() + 2;
    const bool notShown = msaaFocusOff.load(std::memory_order_relaxed) ||
                          (fromFinal && (post.from.load() == static_cast<int>(FocusFrom::kNone) ||
                                         (opts.postChain && post.held.load()) || post_blocked()));
    if (!focus_ready() || stale || notShown) {
        bump(
            kFramesHeld);  // (half the scene drawn into the focus views, or last frame's post not whole: the eyes alone)
        return false;
    }
    std::lock_guard<std::mutex> compose(debug.composeLock);  // (the game's threads never take this one)
    ComPtr<ID3D12Resource> raw;
    DXGI_FORMAT format;
    uint32_t w, h;
    Geometry drawn;
    {
        std::lock_guard<std::mutex> lock(debug.rawLock);
        raw = debug.raw;
        format = debug.rawFormat;
        w = debug.w;
        h = debug.h;
        drawn = debug.rawGeometry;
    }
    const uint64_t serial = debug.copies.load();  // (the copies recorded up to now: this image's)
    if (!raw || !w || !h || !debug_setup()) return false;
    Own own;
    {  // focus_aa's deferred list wrote `raw`: on the session's queue it runs before this; on another, waited for
        std::lock_guard<std::mutex> lock(deferredLastLock);
        // (this frame's only; never across devices: a new session's queue can't wait on the old device's fence)
        // (the layer calls frame() at xrEndFrame before it asks for the image: the frame just closed, or this one)
        const uint64_t now = frames.load(std::memory_order_relaxed);
        if (deferredLastFence && deferredLastQueue && (deferredLastFrame + 1 == now || deferredLastFrame == now) &&
            deferredLastDevice == device.Get()) {
            const bool other = deferredLastQueue != queue.Get();
            deferredImageMatched.fetch_add(1, std::memory_order_relaxed);
            if (other) {
                queue->Wait(deferredLastFence.Get(), deferredLastValue);
                deferredImageWaits.fetch_add(1, std::memory_order_relaxed);
            }
            static std::atomic<int> queueSaid{-1};
            if (queueSaid.exchange(other ? 1 : 0) != (other ? 1 : 0))
                logf("d3d12 multiview: focus aa: the deferred list runs on %s",
                     other ? "another queue than the session's: the focus image waits for its fence"
                           : "the session's queue: the focus image's copy follows it in order");
        }
    }
    // The allocator of three compositions ago: wait for its work (long done at any frame rate), outside every lock the
    // game's threads take.
    const uint64_t n = debug.fenceValue;
    if (n >= 3 && debug.fence->GetCompletedValue() < n - 2) debug.fence->SetEventOnCompletion(n - 2, nullptr);
    // The image in the submitted swap chain image's own format: the compositor reads it by the rule it reads the eyes
    // by (compose_read_format), so a new format next build changes both together. The game's final output is copied
    // into it byte for byte (the bytes its final pass wrote through its own view); the debug view is written through a
    // UAV of that format's group (display-encoded bytes, as a swap chain holds) and copied in.
    const auto chain = static_cast<DXGI_FORMAT>(post.chainFormat.load());
    DXGI_FORMAT group, write, rawGroup, rawWrite;
    const bool known = focus_image_formats(chain, group, write);
    focus_image_formats(format, rawGroup, rawWrite);
    const bool byteCopy = fromFinal && known && (format == chain || rawGroup == group);
    bool storable = true;
    if (!byteCopy) {
        std::lock_guard<std::mutex> lock(post.lock);
        storable = uav_storable(write);
    }
    // (no chain known, or a debug view the adapter can't store in the chain's group: our R8G8B8A8_UNORM, typed)
    const DXGI_FORMAT imageFormat = known && (byteCopy || storable) ? chain : DXGI_FORMAT_R8G8B8A8_UNORM;
    const DXGI_FORMAT stageFormat = known && storable ? write : DXGI_FORMAT_R8G8B8A8_UNORM;
    if (debug.image && (debug.image->GetDesc().Width != w || debug.image->GetDesc().Height != h ||
                        debug.image->GetDesc().Format != imageFormat)) {
        bury(std::move(debug.image));  // (the compositor may still read it this frame)
    }
    if (!byteCopy && debug.stage &&
        (debug.stage->GetDesc().Width != w || debug.stage->GetDesc().Height != h ||
         debug.stage->GetDesc().Format != stageFormat)) {
        bury(std::move(debug.stage));
    }
    const int sayKey = static_cast<int>(imageFormat) * 2 + (byteCopy ? 1 : 0);
    if (post.imageSaid.exchange(sayKey) != sayKey) {
        DXGI_FORMAT finalView;
        {
            std::lock_guard<std::mutex> lock(post.finalLock);
            finalView = post.finalView;
        }
        logf(
            "d3d12 multiview: post: focus image handed as fmt %d (the submitted image's fmt %d; the game's final view "
            "fmt %d; the source fmt %d): %s",
            static_cast<int>(imageFormat), static_cast<int>(chain), static_cast<int>(finalView),
            static_cast<int>(format),
            !known     ? "no submitted colour chain known: typed, read as it is"
            : byteCopy ? "the final pass's bytes copied as they are: read by the compositor as the eyes are"
            : storable
                ? "written through a UAV of its group, then copied: read by the compositor as the eyes are"
                : "the adapter can't store the chain's group through a UAV: typed R8G8B8A8_UNORM, read as it is");
    }
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    if (!debug.image) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                    0,
                                    w,
                                    h,
                                    1,
                                    1,
                                    imageFormat,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    D3D12_RESOURCE_FLAG_NONE};
        if (!vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramDebugImage) ||
            FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                   D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, nullptr,
                                                   IID_PPV_ARGS(&debug.image))))
            return false;
        log_line(fromFinal ? "d3d12 multiview: post: composing the focus views from the game's final output (slice 1, "
                             "after its post: as it is)"
                           : "d3d12 multiview: debug: composing the focus views from the game's scene colour (slice 1, "
                             "before its post; tonemapped by us)");
    }
    if (!byteCopy && !debug.stage) {
        D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, stageFormat, {1, 0}};
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (!vram_room_for(device.Get(), alloc_bytes(device.Get(), d), kVramDebugImage) ||
            FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                   nullptr, IID_PPV_ARGS(&debug.stage))))
            return false;
    }
    ID3D12CommandAllocator* a = debug.allocators[n % 3].Get();
    a->Reset();
    debug.list->Reset(a, debug.pso.Get());
    // (the source of the copy into the image: the raw copy itself, or the stage our shader wrote)
    ID3D12Resource* from = byteCopy ? raw.Get() : debug.stage.Get();
    if (!byteCopy) {
        const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE hd = debug.heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = readable(format);
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Texture2D.MipLevels = 1;
        srvOriginal(device.Get(), raw.Get(), &s, hd);
        hd.ptr += step;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = stageFormat;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uavOriginal(device.Get(), debug.stage.Get(), nullptr, &u, hd);
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Transition = {raw.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        b[1].Transition = {debug.stage.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        barrierOriginal(debug.list.Get(), 2, b);
        ID3D12DescriptorHeap* heaps[] = {debug.heap.Get()};
        debug.list->SetDescriptorHeaps(1, heaps);
        debug.list->SetComputeRootSignature(debug.root.Get());
        debug.list->SetComputeRootDescriptorTable(0, debug.heap->GetGPUDescriptorHandleForHeapStart());
        debug.list->SetComputeRoot32BitConstant(1, fromFinal ? 1u : 0u, 0);
        debug.list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrierOriginal(debug.list.Get(), 2, b);
    }
    {
        D3D12_RESOURCE_BARRIER b[2] = {};
        UINT nb = 0;
        b[nb++].Transition = {debug.image.Get(), 0, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
                              D3D12_RESOURCE_STATE_COPY_DEST};
        if (byteCopy)
            b[nb++].Transition = {raw.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        barrierOriginal(debug.list.Get(), nb, b);
        D3D12_TEXTURE_COPY_LOCATION dst{debug.image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const D3D12_BOX box{0, 0, 0, w, h, 1};  // (the focus views at the source's top left)
        debug.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        for (UINT i = 0; i < nb; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        barrierOriginal(debug.list.Get(), nb, b);
    }
    // The check with the image as handed (any source but the final pass's, checked on its own list).
    std::shared_ptr<Probe> checked;
    if (opts.check && post.from.load(std::memory_order_relaxed) != static_cast<int>(FocusFrom::kFinalPass))
        check_on_image(debug.list.Get(), debug.image.Get(), drawn, checked);
    debug.list->Close();
    ID3D12CommandList* run[] = {debug.list.Get()};
    queue->ExecuteCommandLists(1, run);
    queue->Signal(debug.fence.Get(), ++debug.fenceValue);
    if (checked) {
        checked->fence = debug.fence.Get();
        checked->value.store(debug.fenceValue, std::memory_order_release);
    }
    image = debug.image.Get();
    state = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    {
        std::lock_guard<std::mutex> lock(debug.rawLock);
        debug.imageGeometry = drawn;
        debug.imageGeometryKnown = true;
        debug.imageSerial = serial;
    }
    if (++debug.composed == 1) logf("d3d12 multiview: debug: first focus image composed (%ux%u)", w, h);
    return true;
}

void eye_tangents(const float (&tan)[2][4]) {
    AcquireSRWLockExclusive(&tangentLock);
    std::memcpy(eyeTan, tan, sizeof(eyeTan));
    eyeTanKnown = true;
    ReleaseSRWLockExclusive(&tangentLock);
}

uint64_t debug_serial() {
    std::lock_guard<std::mutex> lock(debug.rawLock);
    return debug.imageSerial;
}

bool debug_geometry(Geometry& out) {
    std::lock_guard<std::mutex> lock(debug.rawLock);
    if (!debug.imageGeometryKnown) return false;
    out = debug.imageGeometry;
    return true;
}

void frame_from(Geometry g, double scale, double scaleY, bool offAxis) {
    eye_size(g.eyeW, g.eyeH);
    std::memcpy(g.given, g.centre, sizeof(g.given));
    g.offAxis = offAxis;
    {
        AcquireSRWLockShared(&tangentLock);
        const bool known = eyeTanKnown;
        float tan[2][4];
        std::memcpy(tan, eyeTan, sizeof(tan));
        ReleaseSRWLockShared(&tangentLock);
        if (offAxis && known) {
            place_off_axis(g,
                           tan);  // the compositor's centres: off the axis, which an asymmetric eye's NDC origin isn't
        } else if (known) {
            std::memcpy(g.tan, tan, sizeof(g.tan));
            g.tanKnown = true;
        }
        static std::atomic<int> saidPlace{-1};
        const int how = offAxis ? (known ? 1 : 2) : 0;
        if (saidPlace.exchange(how) != how) {
            float axis[2][2] = {};
            for (int e = 0; e < 2 && known; ++e) axis_ndc(tan[e], axis[e]);
            logf("d3d12 multiview: box centres %s (the eyes' axes at NDC %.4f %.4f and %.4f %.4f)",
                 how == 1   ? "off each eye's forward axis, placed with the located FOV (as the compositor places them)"
                 : how == 2 ? "off each eye's forward axis, but no located FOV yet: taken as NDC until one comes"
                            : "in each eye's NDC, as the mod gave them",
                 axis[0][0], axis[0][1], axis[1][0], axis[1][1]);
        }
    }
    std::string why;
    if (!geometry_usable(g, scale, scaleY, &why)) {
        if (say(kSayGeometry, 4))
            logf("d3d12 multiview: a frame's focus geometry ignored (%s): the last one stays", why.c_str());
        return;
    }
    focus_size(g, scale, scaleY);
    frame(g);
}

void set_switches(bool secondDraw, bool bind, bool censusOn) {
    if (opts.secondDraw != secondDraw || opts.bind != bind || opts.census != censusOn)
        logf("d3d12 multiview: switches: second draw %s, room bound %s, census %s", secondDraw ? "on" : "OFF (A/B)",
             bind ? "on" : "OFF (A/B)", censusOn ? "on" : "off");
    opts.secondDraw = secondDraw;
    opts.bind = bind;
    opts.census = censusOn;
}

void vram_test(uint64_t usage, uint64_t budget) {
    vramTestUsage.store(usage);
    vramTestBudget.store(budget);
}
void set_vram_guard(uint32_t percent) {
    opts.vramGuardPercent = percent;
}
void vram_restore_ms(double ms) {
    vramRestoreMs = ms > 0 ? ms : 10000;
}
void vram_guard_reset() {  // (the tests, on the thread that calls frame: no shed, no history)
    vramGuard = VramGuard{};
    vramOver.store(false);
    cull_shed(false);
}
uint64_t vram_refused() {
    return vramRefused.load();
}

void set_touch(bool roomsOn, bool rootOn) {
    if (opts.rooms != roomsOn || opts.root != rootOn)
        logf("d3d12 multiview: bisect: second slices %s, root signature append %s", roomsOn ? "on" : "OFF",
             rootOn ? "on" : "OFF");
    opts.rooms = roomsOn;
    opts.root = rootOn;
}

bool focus_source(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, FocusSource& out) {
    out = {};
    Geometry g;
    if (!resource || !list || !(opts.stages & kStageDlss) || !is_active() || post_blocked() || !geometry_now(g))
        return false;
    ID3D12Resource* room = nullptr;
    int how = 0;
    if (room_of(resource)) {
        room = resource;
        how = 1;
    } else {
        AcquireSRWLockShared(&lineageLock);
        if (const auto it = lineage.find(resource); it != lineage.end() && room_of(it->second.room)) {
            room = it->second.room;
            how = it->second.how;
        }
        ReleaseSRWLockShared(&lineageLock);
    }
    if (!room && is_live(resource)) {  // the only single-sample room texture of its format
        const DXGI_FORMAT f = real_desc(resource).Format;
        int found = 0;
        AcquireSRWLockShared(&roomLock);
        for (const auto& [r, info] : rooms)
            if (info.samples == 1 && copy_compatible(info.format, f) && ++found == 1) room = r;
        ReleaseSRWLockShared(&roomLock);
        if (found != 1) room = nullptr;
        how = room ? 4 : 0;
    }
    Room r{};
    if (!room || !room_of(room, &r) || r.samples != 1) {
        if (say(kSaySource, 8))
            logf(
                "d3d12 multiview: dlss: texture %p traced to no single-sample room texture: its focus views aren't "
                "found",
                static_cast<void*>(resource));
        return false;
    }
    out.room = room;
    out.subresource = subresource(0, 1, 0, r.mips, 2);
    out.how = how;
    out.format = r.format;
    focus_rects(g, out.rect, out.density);
    // Slice 1's state (it follows slice 0's: the barriers are mirrored): this list's barriers, else the state the list
    // closed last that moved it left it in; else not known (the caller copies nothing).
    D3D12_RESOURCE_STATES st{};
    uint32_t booked = 0;
    if (state_in_list(state_of(list), room, 0, st)) {
        out.state = st;
        out.stateFrom = 1;
    } else if (submitBook) {  // (our spliced list: the queue's book, when book_refusal takes it)
        const char* why = "";
        (void)booked;
        if (book_state(room, 0, st, why)) {
            out.state = st;
            out.stateFrom = 1;
        } else if (closed_state(room, 0, st)) {
            out.state = st;
            out.stateFrom = 2;
            out.carriedWhy = why;
        }
    } else if (closed_state(room, 0, st)) {  // (carried from the list closed last: never exact by itself)
        out.state = st;
        out.stateFrom = 2;
        const char* why = "";
        closed_state_exact(room, 0, list, st, why);
        out.carriedWhy = why ? why : "closed last, not necessarily submitted last";
    }
    bump(kFocusSources);
    if (say(kSaySource, 8))
        logf("d3d12 multiview: dlss: texture %p's focus views are in room texture %p (%s; fmt %d, state 0x%x %s)",
             static_cast<void*>(resource), static_cast<void*>(room),
             how == 1   ? "itself"
             : how == 2 ? "copied from it"
             : how == 3 ? "made by a pass that read it"
                        : "the only room texture of its format",
             static_cast<int>(r.format), static_cast<unsigned>(out.state),
             out.stateFrom == 1   ? "in the list"
             : out.stateFrom == 3 ? "carried, exact (set by a barrier of a list already submitted on this list's queue)"
             : out.stateFrom == 2 ? "carried from the list closed last that moved it, not exact"
                                  : "NOT known (no barrier in this list or a closed one)");
    return true;
}

// Stage 3: focus view `eye` of a source out of slice 1 into the mod's texture at 0,0 (its upscaler's input). D3D12
// copies a depth-stencil resource only whole: that one goes whole into a stage of ours first (as frame generation's
// copies), the focus view then out of the stage. Refused (0, a line) when slice 1's state isn't known.
SRWLOCK copyStageLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, std::pair<ComPtr<ID3D12Resource>, D3D12_RESOURCE_DESC>> copyStages;
namespace {
void forget_stage(ID3D12Resource* room) {  // (the room texture dropped)
    ComPtr<ID3D12Resource> gone;
    AcquireSRWLockExclusive(&copyStageLock);
    if (const auto it = copyStages.find(room); it != copyStages.end()) {
        gone = std::move(it->second.first);
        copyStages.erase(it);
    }
    ReleaseSRWLockExclusive(&copyStageLock);
    if (gone) bury(std::move(gone));
}
}  // namespace
int focus_copy(ID3D12GraphicsCommandList* l, const FocusSource& src, int eye, ID3D12Resource* ours,
               D3D12_RESOURCE_STATES oursState) {
    Room r{};
    if (!l || !ours || !src.room || eye < 0 || eye > 1 || !(opts.stages & kStageDlss) || !is_active() ||
        post_blocked() || !room_of(static_cast<ID3D12Resource*>(src.room), &r) || r.samples != 1)
        return 0;
    auto* room = static_cast<ID3D12Resource*>(src.room);
    if (!src.stateFrom) {
        if (say(kSayCopyOut, 8))
            logf(
                "d3d12 multiview: dlss: room texture %p's slice 1 state not known in this list (nor carried from a "
                "closed one): focus view %d not copied out (no focus upscale this frame)",
                static_cast<void*>(room), eye);
        return 0;
    }
    const D3D12_RESOURCE_DESC rd = real_desc(room), od = ours->GetDesc();
    if (!copy_compatible(od.Format, rd.Format) || planar_format(od.Format)) {
        if (say(kSayCopyOut, 8))
            logf(
                "d3d12 multiview: dlss: room texture %p fmt %d can't be copied into a texture of fmt %d: focus view "
                "not copied out",
                static_cast<void*>(room), static_cast<int>(rd.Format), static_cast<int>(od.Format));
        return 0;
    }
    const uint32_t* rect = src.rect[eye];
    const UINT w = std::min<UINT>(rect[2], static_cast<UINT>(od.Width)), h = std::min<UINT>(rect[3], od.Height);
    const bool depth = (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    ComPtr<ID3D12Resource> stage;
    if (depth) {
        D3D12_RESOURCE_DESC sd = rd;
        sd.DepthOrArraySize = 1;
        sd.MipLevels = 1;
        sd.Format = format_family(rd.Format);
        sd.Flags = D3D12_RESOURCE_FLAG_NONE;
        sd.Alignment = 0;
        AcquireSRWLockExclusive(&copyStageLock);
        auto& slot = copyStages[room];
        if (slot.first &&
            (slot.second.Width != sd.Width || slot.second.Height != sd.Height || slot.second.Format != sd.Format)) {
            bury(std::move(slot.first));
            slot.first.Reset();
        }
        if (!slot.first) {
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            Own own;
            if (vram_room_for(device.Get(), alloc_bytes(device.Get(), sd), kVramDepthStage) &&
                SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd,
                                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(&slot.first)))) {
                slot.second = sd;
                logf(
                    "d3d12 multiview: dlss: room texture %p is a depth-stencil one (fmt %d): its slice 1 copied whole "
                    "into a stage of ours (fmt %d) before each focus view is copied out",
                    static_cast<void*>(room), static_cast<int>(rd.Format), static_cast<int>(sd.Format));
            }
        }
        stage = slot.first;
        ReleaseSRWLockExclusive(&copyStageLock);
        if (!stage) {
            if (say(kSayCopyOut, 8))
                log_line("d3d12 multiview: dlss: our depth stage refused: focus view not copied out");
            return 0;
        }
    }
    std::vector<D3D12_RESOURCE_BARRIER> to, back;
    auto move = [&](ID3D12Resource* res, UINT sub, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES into) {
        if (from == into) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {res, sub, from, into};
        to.push_back(b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        back.push_back(b);
    };
    move(room, src.subresource, src.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    move(ours, 0, oursState, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{ours, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        from{room, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    from.SubresourceIndex = src.subresource;
    const D3D12_BOX box{rect[0], rect[1], 0, rect[0] + w, rect[1] + h, 1};
    {
        const D3D12_TEXTURE_COPY_LOCATION staged{stage.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        if (!safe_barriers(kSiteFocusCopy, to.data(), to.size()) ||
            !(depth ? safe_copy(kSiteFocusCopy, staged, 0, 0, 0, from, nullptr) &&
                          safe_copy(kSiteFocusCopy, dst, 0, 0, 0, staged, &box)
                    : safe_copy(kSiteFocusCopy, dst, 0, 0, 0, from, &box)))
            return 0;
    }
    Own own;
    if (!to.empty()) barrierOriginal(l, static_cast<UINT>(to.size()), to.data());
    if (!depth) {
        copyRegionOriginal(l, &dst, 0, 0, 0, &from, &box);
    } else {
        D3D12_TEXTURE_COPY_LOCATION whole{stage.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        copyRegionOriginal(l, &whole, 0, 0, 0, &from, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {stage.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        barrierOriginal(l, 1, &b);
        copyRegionOriginal(l, &dst, 0, 0, 0, &whole, &box);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        barrierOriginal(l, 1, &b);
    }
    if (!back.empty()) barrierOriginal(l, static_cast<UINT>(back.size()), back.data());
    bump(kFocusCopies);
    return depth ? 2 : 1;
}

int focus_hand_back(ID3D12GraphicsCommandList* list, ID3D12Resource* gameOutput, int eye, ID3D12Resource* ours,
                    D3D12_RESOURCE_STATES oursState) {
    if (!list || !gameOutput || !ours || eye < 0 || eye > 1 || !(opts.stages & kStageDlss) || !is_active() ||
        post_blocked())
        return 0;
    return hand_back_as(list, gameOutput, eye, ours, oursState, -1);
}
// (`known`: the state the caller knows the room texture is in now, -1: as this list's barriers left it; neither known:
// refused, never a guessed state)
int hand_back_as(ID3D12GraphicsCommandList* list, ID3D12Resource* gameOutput, int eye, ID3D12Resource* ours,
                 D3D12_RESOURCE_STATES oursState, int32_t known) {
    if (room_of(gameOutput)) {
        D3D12_RESOURCE_STATES st{};
        const char* bookWhy = "";
        if (!state_in_list(state_of(list), gameOutput, 0, st) && submitBook && book_state(gameOutput, 0, st, bookWhy))
            known = static_cast<int32_t>(st);
        if (!state_in_list(state_of(list), gameOutput, 0, st)) {
            if (known < 0) {
                if (say(kSayHandBack, 8))
                    logf(
                        "d3d12 multiview: dlss: focus view %d not handed back: room texture %p's state not known in "
                        "this list",
                        eye, static_cast<void*>(gameOutput));
                bump(kHandBacksDropped);
                return 0;
            }
            st = static_cast<D3D12_RESOURCE_STATES>(known);
        }
        if (write_focus(list, gameOutput, st, eye, ours, oursState)) return 1;
        bump(kHandBacksDropped);
        return 0;
    }
    std::lock_guard<std::mutex> lock(handLock);
    for (auto it = pendingHands.begin(); it != pendingHands.end();)  // (one per output and eye: the latest)
        it = it->gameOutput == gameOutput && it->eye == eye ? pendingHands.erase(it) : std::next(it);
    pendingHands.push_back({gameOutput, eye, ours, oursState, frames.load()});
    pendingCount.store(static_cast<uint32_t>(pendingHands.size()));
    if (say(kSayHandBack, 8))
        logf(
            "d3d12 multiview: dlss: focus view %d's upscaled image waits for the game to move its output %p into a "
            "room texture",
            eye, static_cast<void*>(gameOutput));
    return 2;
}

void swapchain_images(const void* chain, ID3D12Resource* const* images, uint32_t n) {
    AcquireSRWLockExclusive(&chainLock);
    for (auto it = chainOf.begin(); it != chainOf.end();) it = it->second == chain ? chainOf.erase(it) : std::next(it);
    for (uint32_t i = 0; i < n; ++i)
        if (images[i]) chainOf[images[i]] = chain;
    ReleaseSRWLockExclusive(&chainLock);
    DXGI_FORMAT image, write;  // (a colour chain's: a depth chain's format is no focus image family)
    if (n && images[0] && focus_image_formats(real_desc(images[0]).Format, image, write))
        post.chainFormat.store(static_cast<int>(real_desc(images[0]).Format));
    logf(
        "d3d12 multiview: post: swap chain %p's %u image(s) known (the final pass is the draw, copy or resolve that "
        "writes one submitted as a projection view)",
        chain, n);
}
void swapchain_gone(const void* chain) {
    AcquireSRWLockExclusive(&chainLock);
    for (auto it = chainOf.begin(); it != chainOf.end();) it = it->second == chain ? chainOf.erase(it) : std::next(it);
    submittedNow.erase(chain);
    ReleaseSRWLockExclusive(&chainLock);
}
void submitted(const SubmittedView* subs, uint32_t n) {
    std::unordered_map<const void*, SubmittedLayout> now;
    for (uint32_t v = 0; v < n && v < 2; ++v) {
        SubmittedLayout& lay = now[subs[v].chain];
        lay.on[v] = true;
        lay.x[v] = subs[v].x;
        lay.y[v] = subs[v].y;
        lay.w[v] = subs[v].w;
        lay.h[v] = subs[v].h;
    }
    AcquireSRWLockExclusive(&chainLock);
    const bool changed =
        now.size() != submittedNow.size() || std::any_of(now.begin(), now.end(), [](const auto& e) {
            const auto it = submittedNow.find(e.first);
            return it == submittedNow.end() || std::memcmp(&it->second, &e.second, sizeof(SubmittedLayout)) != 0;
        });
    submittedNow = std::move(now);
    ReleaseSRWLockExclusive(&chainLock);
    if (changed && n)
        logf(
            "d3d12 multiview: post: submitted projection views: view 0 on %p at %d,%d %dx%d, view 1 on %p at %d,%d "
            "%dx%d",
            subs[0].chain, subs[0].x, subs[0].y, subs[0].w, subs[0].h, n > 1 ? subs[1].chain : nullptr,
            n > 1 ? subs[1].x : 0, n > 1 ? subs[1].y : 0, n > 1 ? subs[1].w : 0, n > 1 ? subs[1].h : 0);
}
void set_source_hold(uint32_t ms) {
    sourceHoldMs.store(ms);
}
void set_post_chain(bool on) {
    opts.postChain = on;
}
const void* scene_room() {
    return post.sceneRoom.load();
}
int post_source() {
    return post.from.load();
}
uint64_t final_passes() {
    return post.finalPasses.load();
}
void set_stages(uint32_t stages, bool debugImage) {
    const uint32_t now = recording.load() ? stages : 0;
    if (opts.stages != now || opts.debugImage != debugImage)
        logf("d3d12 multiview: stages now %u%s, debug image %s", now,
             now != stages ? (" (" + std::to_string(stages) + " asked: no stage without the table hooks)").c_str() : "",
             debugImage ? "on" : "off");
    opts.stages = now;
    opts.debugImage = debugImage;
}
void post_any_adapter(bool any) {
    post.anyAdapter.store(any);
    int was = 1;
    if (any) post.block.compare_exchange_strong(was, 0);
}
bool post_on() {
    return !post_blocked();
}
void validate_counts(uint64_t& checked, uint64_t& refusedCalls) {
    checked = validated.load();
    refusedCalls = validateRefused.load();
}
void set_check(bool on) {
    opts.check = on;
    post.checkDue.store(on);
}
bool check_last(double& focus, double& eye, double& ratio, bool& held) {
    std::lock_guard<std::mutex> lock(post.lock);
    focus = post.lastFocus;
    eye = post.lastEye;
    ratio = post.lastRatio;
    held = post.checkHold.load();
    return post.checksDone > 0;
}
uint32_t check_count(int& lastSource) {
    std::lock_guard<std::mutex> lock(post.lock);
    lastSource = post.lastCheckSource;
    return post.checksDone;
}
void set_validate(bool on) {
    opts.validate = on;
}
void probe_last(uint32_t& done, uint32_t& slice0Changed, uint32_t& slice1Differs) {
    done = post.probesDone.load();
    slice0Changed = post.lastChanged.load();
    slice1Differs = post.lastDiffers.load();
}
void probe_now() {
    post.nextProbe.store(0);
}
uint32_t heap_tail(ID3D12DescriptorHeap* heap) {
    AcquireSRWLockShared(&grownLock);
    const auto it = grownHeaps.find(heap);
    const UINT tail = it != grownHeaps.end() ? it->second : 0;
    ReleaseSRWLockShared(&grownLock);
    return tail;
}

void own_begin() {
    ++ownCalls;
}
void own_end() {
    --ownCalls;
}
bool running() {
    return hooked.load();
}
bool focus_ready() {
    return focusOn.load(std::memory_order_acquire) && !msaaFocusOff.load(std::memory_order_acquire);
}
void twin_queue(uint64_t& cachedHits, uint64_t& misses) {
    cachedHits = queuedHits.load();
    misses = queuedMisses.load();
}
void coverage_gate(double share, uint32_t inARow) {
    gate.share = share;
    gate.frames = inARow;
}
void final_input_rooms_only(bool on) {
    finalRoomsOnly.store(on);
}
void tail_ours_off(bool on) {
    tailOursOff.store(on);
}
void deferred_tail_off(bool on) {
    deferredTailOff.store(on);
}
bool is_room(const void* texture) {
    return room_of(static_cast<ID3D12Resource*>(const_cast<void*>(texture)));
}
void display_tail_off(bool on) {
    tailOff.store(on);
    std::lock_guard<std::mutex> lock(post.tailLock);
    post.tailRooms.clear();
    post.tailDrawn.clear();
}
void doubling_frames(uint32_t n) {
    doublingFrames.store(n);
}
bool doubling_on() {
    return doublingOn.load(std::memory_order_acquire);
}
DoublingCounts doubling_counts() {
    DoublingCounts c;
    c.blockers = blockers.load();
    c.mixed = mixedDraws.load();
    c.twinWaits = twinWaits.load();
    c.stereoDraws = stereoRoomDraws.load();
    c.doubled = doubledAll.load();
    c.pending = stereoPending.load();
    c.sessionOff = refusedDrawn.load();
    return c;
}
EiCounts ei_counts() {
    EiCounts c;
    c.doubled = counts[kDoubledIndirect].load();
    c.batches = argBatches.load();
    c.dispatches = argDispatches.load();
    c.barriers = argBarriers.load();
    return c;
}
void set_ei_batch(bool on, bool cuts) {
    opts.eiBatch = on;
    eiBatchCuts = cuts;
}
void set_focus_cull(uint32_t cullMode, uint32_t proof, const FocusCullTest& test) {
    focusCullMode.store(cullMode);
    focusCullProofMode.store(proof);
    fc.test = test;
    fc.off.store(false);  // (the tests: a control that turned it off)

    if (cullMode == 1) aa_state_hooks(true);  // (the vertex buffers bound: stage 3's focus draws)
    splitNoFocus.store(test.noFocusDraw);
    splitMasksBlock.store(test.masksBlock);
    fc.barrierIndex.store(0);
    fc.lastSampleTick = 0;
    if (test.traceIn) {  // (the trace: that many frames on)
        cullTraceFrame.store(frames.load() + test.traceIn);
        logf(
            "d3d12 multiview: focus cull trace: frame %llu traced (%u frames on): each list's events on the followed "
            "buffers, logged at its submission",
            static_cast<unsigned long long>(frames.load() + test.traceIn), test.traceIn);
    }
}
void set_periphery_mip(float eyeLevels) {
    const float v = periphery_mip_clamp(eyeLevels);
    const float was = mipEyes.exchange(v, std::memory_order_relaxed);
    if (was == v) return;
    logf(
        "d3d12 multiview: periphery texture detail: eyes %+.2f mip level(s), focus views +0 (from the next frame's "
        "constants)%s; twins so far %llu with the bias (%llu samples), %llu without",
        v,
        !mipTwins.load() ? " - NOT applied: the twins carry no bias (no mod opt-in)"
        : v == 0         ? " - off: the game's detail"
                         : "",
        static_cast<unsigned long long>(mipTwinsMade.load()), static_cast<unsigned long long>(mipSamples.load()),
        static_cast<unsigned long long>(mipWithout.load()));
}
void set_periphery_mip_twins(bool on) {
    mipTwins.store(on);
}
PeripheryMipCounts periphery_mip_counts() {
    PeripheryMipCounts c;
    c.on = mipTwins.load();
    c.levels = mipEyes.load();
    c.twins = mipTwinsMade.load();
    c.samples = mipSamples.load();
    c.without = mipWithout.load();
    c.eyeDraws = mipEyeDraws.load();
    return c;
}

FocusCullCounts focus_cull_counts(bool readNow) {
    if (readNow) cull_read(true);
    FocusCullCounts c;
    c.cullPipes = fc.cullPipes.load();
    c.finalizePipes = fc.finalizePipes.load();
    c.dispatches = fc.dispatches.load();
    c.dual = fc.dual.load();
    c.finalizes = fc.finalizes.load();
    c.barriers = fc.barriers.load();
    c.copies = fc.copies.load();
    c.skipped = fc.skipped.load();
    c.samples = fc.samples.load();
    c.proofPass = fc.proofPass.load();
    c.proofCheck = fc.proofCheck.load();
    c.off = fc.off.load();
    c.splitDraws = splitDraws.load();
    c.splitIndirect = splitIndirect.load();
    c.splitCulled = splitCulled.load();
    c.splitBlocked = splitBlocked.load();
    c.splitEyeMasks = splitEyeMasks.load();
    c.flagTwins = flagTwinsMade.load();
    c.dropped = fc.dropped.load();
    AcquireSRWLockShared(&fc.lock);
    c.commands = fc.last.commands;
    c.equal = fc.last.equal;
    c.greater = fc.last.greater;
    c.culled = fc.last.culled;
    c.gameInstances = fc.last.gameInstances;
    c.ourInstances = fc.last.ourInstances;
    c.gameCounts = fc.lastGame;
    c.ourCounts = fc.lastOurs;
    c.refollows = fc.refollows.load();
    c.setups = fc.setups.size();
    c.setupsRefused = fc.setupsRefused.load();
    c.setupsLetGo = fc.setupsLetGo.load();
    c.notCulled = fc.notCulled.load();
    for (int i = 0; i < kLefts; ++i) c.left[i] = cullDrawsLeft[i].load();
    c.orderViolations = cullOrderViolations.load();
    c.uavsKnown = fc.uavsKnown.load();
    c.reflectedInline = fc.reflectedInline.load();
    c.fixedViews = fc.fixedHits.load();
    c.ringViews = fc.ringViews.load();
    c.eyesFrustums = fc.eyesFrustums.load();
    c.geometryMismatches = cullGeometryMismatch.load();
    c.oursBytes = fc.oursBytes;
    c.vramCull = vramMade[kVramCull].load();
    c.shed = cullShed.load();
    AcquireSRWLockShared(&fc.lock);
    for (const auto& [r, set] : fc.setups) c.suspendedNow += set->suspended.load() ? 1 : 0;
    ReleaseSRWLockShared(&fc.lock);
    ReleaseSRWLockShared(&fc.lock);
    return c;
}
uint64_t count(Count which) {
    return which < kCounts ? counts[which].load(std::memory_order_relaxed) : 0;
}

HookTime hook_time(HookKind kind) {
    HookTime t;
    if (kind >= kHookKinds) return t;
    const HookStats& s = hookStats[kind];
    t.calls = s.calls.load(std::memory_order_relaxed);
    t.threads = s.threads.load(std::memory_order_relaxed);
    t.oursMs = ms(s.ours.load(std::memory_order_relaxed));
    t.d3d12Ms = ms(s.d3d12.load(std::memory_order_relaxed));
    t.slowestMs = ms(s.slowest.load(std::memory_order_relaxed));
    return t;
}
void hook_timing(bool always) {
    timingAlways.store(always);
}

// ---- the focus views' temporal AA (SqvfrD3D12MultiView::focus_aa): FSR at 1x on each focus view ----
//
// The focus views of the game's temporal-AA inputs (colour, depth, motion) copied out of slice 1 (focus_copy), the
// vectors made focus pixels (x density, plus the box's move: kFocusMvCs), FSR on the list given, its output handed back
// into slice 1 where the game's output for that eye goes (focus_hand_back). Off unless [experiment] focus_aa=1.
namespace {
struct FocusAa {
    std::mutex lock;  // one recording at a time (the eyes may come from two threads)
    ID3D12Device* device = nullptr;  // (identity: the device everything below was made on)
    bool tried = false, ready = false;
    bool fsrOk = false;  // FSR started (without it, the mod's upscaler alone)
    std::string why;  // not ready: why (logged once)
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;  // ours: kRing frames x 2 eyes x (SRV, UAV)
    UINT step = 0;
    struct Eye {
        fsr::View12* view = nullptr;
        ComPtr<ID3D12Resource> colour, depth, vectorsIn, vectors, output;
        DXGI_FORMAT formats[4] = {};  // colour, depth, the game's vectors, output: as the textures were made
        uint32_t w = 0, h = 0;
        FocusAaHistory history;
        bool said = false;
        bool saidMod = false;  // the first focus view done by the mod's upscaler logged (even after an FSR line)
        bool modWorked = false;  // the mod's upscaler did one: no FSR after it this session (no switching pops)
        uint64_t lastFrame = 0;  // frames when it last ran (a gap: the history reset)
    } eyes[2];
    uint64_t slot = 0;  // the ring's next pair
    // The last second's tally (one line a second while it runs).
    ULONGLONG secondStart = 0;
    uint64_t byMod[2] = {}, byFsr[2] = {}, notDone[2] = {}, resets[kAaResets] = {};
};
FocusAa aa;
constexpr UINT kAaRing = 32;
// The mod's upscaler (set_focus_upscaler), called under aa.lock.
FocusUpscaleFn upscaler = nullptr;
void* upscalerContext = nullptr;

// A new device (a new session): what was made on the old one let go (FSR's contexts retired, textures buried), made
// again on the new one at its first use.
void aa_reset_for(ID3D12Device* d) {
    std::lock_guard<std::mutex> lock(aa.lock);
    if (aa.device == d) return;
    for (FocusAa::Eye& e : aa.eyes) {
        if (e.view) fsr::release12(e.view, frames.load());
        ComPtr<ID3D12Resource>* const owned[] = {&e.colour, &e.depth, &e.vectorsIn, &e.vectors, &e.output};
        for (ComPtr<ID3D12Resource>* t : owned)
            if (*t) bury(std::move(*t));
        e = FocusAa::Eye{};
    }
    aa.root.Reset();
    aa.pso.Reset();
    aa.heap.Reset();
    aa.tried = aa.ready = false;
    aa.why.clear();
    aa.device = d;
}

DXGI_FORMAT aa_typed(DXGI_FORMAT f) {  // a typeless format's float (or unorm) reading: FSR makes views of ours
    switch (format_family(f)) {
        case DXGI_FORMAT_R32_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16G16_TYPELESS:
            return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:
            return f;
    }
}

bool aa_setup(ID3D12Device* d) {
    if (aa.ready) return true;
    if (aa.tried) return false;
    aa.tried = true;
    Own own;
    const std::wstring folder;  // (AMD's DLLs beside Sim-QVFR or the game)
    aa.fsrOk = fsr::start12(d, folder.c_str(), fsr::Provider::Newest, aa.why);
    // (with the mod's upscaler asked for, FSR is only its fallback: the rest is set up without it)
    if (!aa.fsrOk && !(opts.focusAaFlags & kFocusAaModUpscaler)) return false;
    if (!aa.fsrOk && say(kSayFocusAaFsrOff, 1))
        logf(
            "d3d12 multiview: focus aa: FSR didn't start (%s): the mod's upscaler alone (a focus view it declines "
            "keeps the game's own output)",
            aa.why.c_str());
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(kFocusMvCs, sizeof(kFocusMvCs) - 1, "mv12_focus_mv", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &code, &errors))) {
        aa.why = "the vectors' shader didn't compile";
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}};
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 6};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {1, &ranges[0]};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[2].DescriptorTable = {1, &ranges[1]};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
        FAILED(rootOriginal(d, 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&aa.root)))) {
        aa.why = "the vectors' root signature";
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = aa.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kAaRing * 4,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&aa.pso))) ||
        FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&aa.heap)))) {
        aa.why = "the vectors' pipeline or heap";
        return false;
    }
    aa.step = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    aa.ready = true;
    return true;
}

bool aa_texture(ID3D12Device* d, ComPtr<ID3D12Resource>& t, uint32_t w, uint32_t h, DXGI_FORMAT f, bool uav,
                D3D12_RESOURCE_STATES state) {
    if (t) {
        const D3D12_RESOURCE_DESC od = t->GetDesc();
        if (od.Width == w && od.Height == h && od.Format == f) return true;
        vram_unmade(kVramAa, alloc_bytes(d, od));  // (net: let go)
        bury(std::move(t));
    }
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 w,
                                 h,
                                 1,
                                 1,
                                 f,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
    Own own;
    if (!vram_room_for(d, alloc_bytes(d, rd), kVramAa) ||
        FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&t)))) {
        t.Reset();
        return false;
    }
    return true;
}

void aa_tally_log() {  // (under aa.lock) one line a second while it runs
    const ULONGLONG now = GetTickCount64();
    if (!aa.secondStart) aa.secondStart = now;
    if (now - aa.secondStart < 1000) return;
    if (aa.byMod[0] + aa.byMod[1] + aa.byFsr[0] + aa.byFsr[1] + aa.notDone[0] + aa.notDone[1])
        logf(
            "d3d12 multiview: focus aa: last second, left: by the mod's upscaler %llu / by FSR %llu / not %llu; right: "
            "by the mod's upscaler %llu / by FSR %llu / not %llu; history resets: %llu first frame, %llu size, %llu "
            "density, %llu box jump, %llu the game's",
            static_cast<unsigned long long>(aa.byMod[0]), static_cast<unsigned long long>(aa.byFsr[0]),
            static_cast<unsigned long long>(aa.notDone[0]), static_cast<unsigned long long>(aa.byMod[1]),
            static_cast<unsigned long long>(aa.byFsr[1]), static_cast<unsigned long long>(aa.notDone[1]),
            static_cast<unsigned long long>(aa.resets[kAaFirst]), static_cast<unsigned long long>(aa.resets[kAaSize]),
            static_cast<unsigned long long>(aa.resets[kAaDensity]), static_cast<unsigned long long>(aa.resets[kAaJump]),
            static_cast<unsigned long long>(aa.resets[kAaGame]));
    aa.secondStart = now;
    for (int e = 0; e < 2; ++e) aa.byMod[e] = aa.byFsr[e] = aa.notDone[e] = 0;
    std::fill(std::begin(aa.resets), std::end(aa.resets), 0);
}

int aa_refuse(const char* why, int eye) {  // (under aa.lock)
    ++aa.notDone[eye & 1];
    aa_count(why);
    if (say(kSayFocusAa, 12))
        logf("d3d12 multiview: focus aa: focus view %d not anti-aliased: %s (the game's own output stays)", eye, why);
    aa_tally_log();
    return 0;
}
}  // namespace

bool list_state(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, uint32_t subresource,
                D3D12_RESOURCE_STATES& out) {
    if (!list || !resource || !(opts.stages & kStagePost)) return false;
    return state_in_list(state_of(list), resource, subresource, out);
}

int focus_aa_arm(const FocusAaInputs& in) { return aa_arm(in); }
void set_tail_wanted(uint32_t n) {
    tailWanted.store(n ? n : 4096);
}
void set_screen_masks(bool on) {
    opts.screenMasks = on;
    aa_state_hooks(on || aa_auto());  // (the root CBVs and heaps the lists set)
}
void set_mask_writers(bool on) {
    opts.maskWriters = on;
}
ScreenMaskCounts screen_mask_counts() {
    ScreenMaskCounts c;
    c.producerDraws = maskProducerDraws.load();
    c.producerRefused = maskProducerRefused.load();
    c.copies = maskCopiesMade.load();
    c.reads = maskReadsDone.load();
    c.tableWrites = maskTableWrites.load();
    c.resolvedBits = maskBitsNow.load();
    std::lock_guard<std::mutex> lock(maskLock);
    c.keys = static_cast<uint32_t>(maskKeys.size());
    return c;
}
std::vector<std::string> screen_mask_ao_lines() {
    std::lock_guard<std::mutex> lock(aoLinesLock);
    std::vector<std::string> out(aoLines.begin(), aoLines.end());
    aoLines.clear();
    return out;
}
void set_focus_aa_for_tests(bool on, int32_t flags) {
    opts.focusAa = on;
    opts.focusAaFlags = flags;
    aa_state_hooks(on || opts.screenMasks);  // (off: the shipping hook set again, as without focus_aa's triggers)
    if (!on) release_held(true);
}
bool queue_focus_job_for_tests(ID3D12GraphicsCommandList* list, int eye, ID3D12Resource* colour, ID3D12Resource* depth,
                               ID3D12Resource* motion, ID3D12Resource* target) {
    if (!aa_auto() || !list || eye < 0 || eye > 1) return false;
    ListState& s = state_of(list);
    AaJob j;
    j.gameList = list;
    j.eye = eye;
    j.in[0] = colour, j.in[1] = depth, j.in[2] = motion;
    j.target = target;
    j.flags = opts.focusAaFlags & (kFocusAaHdr | kFocusAaDepthInverted);
    j.exactOnly = true;
    j.site = kAaSiteAfterUpscaler;
    j.frame = frames.load(std::memory_order_relaxed) + 1;
    j.writeMark = s.roomWrites.size();
    j.gen = s.recordGen;
    aa_queue(j);
    return true;
}
bool hold_in_capture_for_tests(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) {
    std::lock_guard<std::mutex> lock(aaJobLock);
    for (FinalCapture& f : aaFinals)
        if (f.gameList == list && !f.submitted) {
            f.readRefs.emplace_back(resource);
            return true;
        }
    return false;
}
void deferred_image_counts(uint64_t& matched, uint64_t& waits) {
    matched = deferredImageMatched.load();
    waits = deferredImageWaits.load();
}
void camera_motion_counts(uint32_t& checked, uint32_t& found) {
    checked = packingChecked.load();
    found = packingFound.load();
}
double deferred_cpu_ms(double* book) {
    if (book) *book = ms(aaBookTicks.load());
    return ms(aaDeferredTicks.load());
}
void deferred_views(uint64_t& done, uint64_t& dropped) {
    done = aaSpliced.load();
    dropped = aaSpliceDropped.load();
}
void deferred_counts(uint64_t& deferredLists, uint64_t& finals, uint64_t& refused) {
    deferredLists = aaDeferredLists.load();
    finals = aaFinalsDone.load();
    refused = aaFinalsRefused.load();
}

void set_focus_upscaler(FocusUpscaleFn fn, void* context) {
    std::lock_guard<std::mutex> lock(aa.lock);
    upscaler = fn;
    upscalerContext = context;
    logf("d3d12 multiview: focus aa: the mod's upscaler %s",
         fn ? "set (used with its start flag, FSR the fallback)" : "removed (FSR)");
}

int focus_aa(const FocusAaInputs& in) {
    // (every exit says why: the per-second "not done, by reason" line counts it even when its own line is spent)
    if (!opts.focusAa) return aa_count("focus_aa off (the player's [experiment] focus_aa)"), 0;
    if (!in.list || in.eye < 0 || in.eye > 1 ||
        (!(in.ours[0] && in.oursOut) && (!in.colour || !in.depth || !in.motion || !in.gameOutput)))
        return aa_count("an input, the list or the output missing"), 0;
    if (!is_active()) return aa_count("the focus views aren't drawn now (doubling off or the session not running)"), 0;
    if (post_blocked()) return aa_count("post blocked (the post line says why)"), 0;
    if (in.list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        std::lock_guard<std::mutex> lock(aa.lock);
        return aa_refuse("a list that isn't a direct one", in.eye);
    }
    ComPtr<ID3D12Device> d;
    if (FAILED(in.list->GetDevice(IID_PPV_ARGS(&d)))) return aa_count("the list's device not answered"), 0;
    aa_reset_for(d.Get());  // (a device other than the one ours were made on)
    std::lock_guard<std::mutex> lock(aa.lock);
    // The mod's upscaler asked for (its start flag): exact states only, whether or not it has set one yet.
    const bool strict = (opts.focusAaFlags & kFocusAaModUpscaler) != 0;
    fsr::collect12(frames.load());
    if (!aa_setup(d.Get())) {
        if (say(kSayFocusAaSetup, 1))
            logf("d3d12 multiview: focus aa: off for the session: %s (the focus views keep the game's own output)",
                 aa.why.c_str());
        return aa_count("off for the session (FSR or our shader didn't start: the line above)"), 0;
    }
    Geometry g;
    if (in.geometrySlot >= 0) {  // (the frame the final pass we draw again was recorded with)
        AcquireSRWLockShared(&geometryLock);
        g = slotGeometry[static_cast<uint32_t>(in.geometrySlot) % kFrames];
        ReleaseSRWLockShared(&geometryLock);
        if (!g.focusW || !g.focusH) return aa_refuse("no focus geometry in the final pass's slot", in.eye);
    } else if (!geometry_now(g)) {
        return aa_refuse("no focus geometry yet", in.eye);
    }
    const bool oursPath = in.ours[0] && in.ours[1] && in.ours[2] && in.oursOut;
    FocusSource src[3];
    ID3D12Resource* tex[3] = {in.colour, in.depth, in.motion};
    static const char* kInput[3] = {"its colour", "its depth", "its motion vectors"};
    for (int i = 0; i < 3 && oursPath; ++i) {  // (ours: laid out as slice 1, in a state we keep)
        src[i].room = in.ours[i];
        src[i].format = in.ours[i]->GetDesc().Format;
        src[i].state = in.oursState;
        src[i].stateFrom = 1;
        src[i].how = 1;
        focus_rects(g, src[i].rect, src[i].density);
    }
    for (int i = 0; i < 3 && !oursPath; ++i) {
        if (!focus_source(in.list, tex[i], src[i])) {
            char t[96];
            std::snprintf(t, sizeof(t), "%s has no focus views the core can find", kInput[i]);
            return aa_refuse(t, in.eye);
        }
    }
    // (d3d12_multiview_logic.h: a state never known refused; with the strict flag, a carried one and a hand-back
    // that would wait for a later list too)
    const int stateFrom[3] = {src[0].stateFrom, src[1].stateFrom, src[2].stateFrom};
    // Exact states only with the mod's upscaler, and at the final pass (in.exactOnly): a carried state only when exact.
    const bool exact = strict || in.exactOnly;
    if (const char* why = oursPath ? nullptr : focus_aa_strict_refusal(exact, stateFrom, room_of(in.gameOutput))) {
        for (int i = 0; i < 3; ++i)  // (which input: its room, the state carried and why not exact, to fix it)
            if (src[i].stateFrom != 1 && src[i].stateFrom != 3 && say(kSayFocusAaWhich, 8))
                logf("d3d12 multiview: focus aa: focus view %d: %s's room texture %p (fmt %d) state 0x%x %s%s", in.eye,
                     kInput[i], static_cast<void*>(src[i].room), static_cast<int>(src[i].format), src[i].state,
                     src[i].stateFrom == 2 ? "carried from a closed list, not exact: " : "not known in this list",
                     src[i].stateFrom == 2 ? src[i].carriedWhy : "");
        return aa_refuse(why, in.eye);
    }
    FocusAa::Eye& me = aa.eyes[in.eye];
    const uint32_t w = src[0].rect[in.eye][2], h = src[0].rect[in.eye][3];
    if (!w || !h) return aa_refuse("an empty focus view", in.eye);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const DXGI_FORMAT formats[4] = {aa_typed(src[0].format), aa_typed(src[1].format), aa_typed(src[2].format),
                                    aa_typed((oursPath ? in.oursOut : in.gameOutput)->GetDesc().Format)};
    const bool remade = me.w != w || me.h != h || std::memcmp(me.formats, formats, sizeof(formats)) != 0;
    if (!aa_texture(d.Get(), me.colour, w, h, formats[0], false, read) ||
        !aa_texture(d.Get(), me.depth, w, h, formats[1], false, read) ||
        !aa_texture(d.Get(), me.vectorsIn, w, h, formats[2], false, read) ||
        !aa_texture(d.Get(), me.vectors, w, h, DXGI_FORMAT_R16G16_FLOAT, true, read) ||
        !aa_texture(d.Get(), me.output, w, h, formats[3], true, D3D12_RESOURCE_STATE_COPY_SOURCE))
        return aa_refuse("a texture of ours not made (the memory guard, or a format refused)", in.eye);
    if (remade || (!me.view && !strict)) {
        if (me.view) fsr::release12(me.view, frames.load());
        me.view = nullptr;
        me.w = w, me.h = h;
        std::memcpy(me.formats, formats, sizeof(formats));
        me.history = {};
        me.said = me.saidMod = false;
    }
    // FSR's context: made when FSR runs (with the mod's upscaler, only as its fallback).
    unsigned fsrResult = 0;
    const auto fsr_view = [&]() {
        if (!aa.fsrOk) return false;
        if (!me.view) {
            Own own;
            me.view = fsr::create12(d.Get(), w, h, w, h, (in.flags & kFocusAaDepthInverted) != 0,
                                    (in.flags & kFocusAaHdr) != 0, fsrResult);
        }
        return me.view != nullptr;
    };
    if (!strict && !fsr_view()) {
        char t[96];
        std::snprintf(t, sizeof(t), "FSR refused a %ux%u context (result 0x%08x)", w, h, fsrResult);
        return aa_refuse(t, in.eye);
    }
    // The history: kept, reprojected by the box's move, or reset (and why).
    const FocusPlace place = focus_place(g, in.eye);
    float shift[2];
    // (a frame it didn't run in: the history it holds isn't the frame before)
    const uint64_t frameNow = frames.load(std::memory_order_relaxed);
    const bool gap = me.lastFrame && frameNow > me.lastFrame + 1;
    const int reset = focus_aa_reset(me.history, place, (in.flags & kFocusAaReset) != 0 || gap,
                                     std::clamp(opts.focusAaJumpPercent, 1u, 100u) / 100.0, shift);
    float moved[2] = {0, 0};  // (the box's move as the log tells it, before the history takes this frame's place)
    if (me.history.have)
        for (int c = 0; c < 2; ++c) moved[c] = (place.origin[c] - me.history.last.origin[c]) * place.density[c];
    if (reset == kAaSize || reset == kAaDensity || reset == kAaJump || reset == kAaFirst) shift[0] = shift[1] = 0;
    // The GPU profile: its pieces timed in our deferred list only (never inside a game's render pass).
    const bool timedHere = prof::on() && in.list == deferredRecording;
    const uint64_t timedIn = timedHere ? prof::begin(in.list) : 0;
    // The focus views out of slice 1 (the core moves slice 1 from its state and back).
    ID3D12Resource* ours[3] = {me.colour.Get(), me.depth.Get(), me.vectorsIn.Get()};
    for (int i = 0; i < 3 && !oursPath; ++i)
        if (!focus_copy(in.list, src[i], in.eye, ours[i], read))
            return aa_refuse("a focus view not copied out (the core's line above says why)", in.eye);
    if (oursPath) {  // the eye's rect out of each texture of ours (from its rest state and back)
        const uint32_t* rc = src[0].rect[in.eye];
        const D3D12_BOX box{rc[0], rc[1], 0, rc[0] + rc[2], rc[1] + rc[3], 1};
        D3D12_RESOURCE_BARRIER b[6] = {};
        UINT nb = 0;
        for (int i = 0; i < 3; ++i) {
            if (i && in.ours[i] == in.ours[0]) continue;
            b[nb++].Transition = {in.ours[i], 0, in.oursState, D3D12_RESOURCE_STATE_COPY_SOURCE};
        }
        for (int i = 0; i < 3; ++i) b[nb++].Transition = {ours[i], 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
        Own own;
        barrierOriginal(in.list, nb, b);
        for (int i = 0; i < 3; ++i) {
            D3D12_TEXTURE_COPY_LOCATION to{ours[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                from{in.ours[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            copyRegionOriginal(in.list, &to, 0, 0, 0, &from, &box);
        }
        for (UINT i = 0; i < nb; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        barrierOriginal(in.list, nb, b);
    }
    prof::end(in.list, timedIn, prof::kAaCopyIn);
    const float density[2] = {src[0].density[0], src[0].density[1]};
    const float scale[2] = {(in.motionScale[0] ? in.motionScale[0] : 1.0f) * density[0],
                            (in.motionScale[1] ? in.motionScale[1] : 1.0f) * density[1]};
    bool upscaled = false;  // by the mod's upscaler (else FSR)
    bool asked = false;     // the mod's upscaler was asked
    {
        Own own;
        ID3D12GraphicsCommandList* l = in.list;
        // The vectors: ours, focus pixels (x density + the box's move), into RG16F.
        const UINT base = static_cast<UINT>((aa.slot++ % kAaRing) * 4 + in.eye * 2);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = aa.heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = aa.heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(base) * aa.step;
        gpu.ptr += static_cast<UINT64>(base) * aa.step;
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = formats[2];
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        d->CreateShaderResourceView(me.vectorsIn.Get(), &sv, cpu);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R16G16_FLOAT;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu2 = cpu;
        cpu2.ptr += aa.step;
        d->CreateUnorderedAccessView(me.vectors.Get(), nullptr, &uv, cpu2);
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Transition = {me.vectors.Get(), 0, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        b[1].Transition = {me.output.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        const uint64_t timedVectors = timedHere ? prof::begin(l) : 0;
        barrierOriginal(l, 2, b);
        ID3D12DescriptorHeap* heaps[] = {aa.heap.Get()};
        l->SetDescriptorHeaps(1, heaps);
        l->SetComputeRootSignature(aa.root.Get());
        l->SetPipelineState(aa.pso.Get());
        const float c[4] = {scale[0], scale[1], shift[0], shift[1]};
        const uint32_t size[2] = {w, h};
        l->SetComputeRoot32BitConstants(0, 4, c, 0);
        l->SetComputeRoot32BitConstants(0, 2, size, 4);
        D3D12_GPU_DESCRIPTOR_HANDLE gpu2 = gpu;
        gpu2.ptr += aa.step;
        l->SetComputeRootDescriptorTable(1, gpu);
        l->SetComputeRootDescriptorTable(2, gpu2);
        l->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        b[0].Transition = {me.vectors.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read};
        barrierOriginal(l, 1, b);
        prof::end(l, timedVectors, prof::kAaVectors);
        const uint64_t timedEvaluate = timedHere ? prof::begin(l) : 0;
        // FSR: the eye's jitter as the focus view drew it (x density), its vectors ours.
        fsr::Evaluation e;
        e.width = w;
        e.height = h;
        e.jitterX = in.jitter[0] * density[0];
        e.jitterY = in.jitter[1] * density[1];
        e.reset = reset != kAaKeep;
        e.frameMs = in.frameMs > 0 ? in.frameMs : 11.1f;
        e.cameraNear = in.cameraNear > 0 ? in.cameraNear : 0.1f;
        e.cameraFar = in.cameraFar > 0 ? in.cameraFar : 10000.0f;
        e.fovY = in.fovY > 0 ? in.fovY : 1.5f;
        // The mod's upscaler first (its start flag and one set), on our copies, under this scope and aa.lock.
        if (strict && upscaler) {
            FocusUpscale u;
            u.list = l;
            u.eye = in.eye;
            u.colour = me.colour.Get();
            u.depth = me.depth.Get();
            u.motion = me.vectors.Get();
            u.output = me.output.Get();
            u.width = w, u.height = h;
            u.density[0] = density[0], u.density[1] = density[1];
            u.jitter[0] = e.jitterX, u.jitter[1] = e.jitterY;
            u.reset = e.reset;
            u.gameList = spliceGameList ? spliceGameList : static_cast<const void*>(l);
            u.exposure = in.exposure;
            u.exposureWanted = in.exposureWanted;
            asked = true;
            upscaled = upscaler(upscalerContext, u);
            if (upscaled) me.modWorked = true;
        }
        bool evaluated = upscaled, fsrRan = false;
        unsigned result = 0;
        // (once the mod's upscaler worked, never FSR in its place: switching between them pops)
        if (!upscaled && !(asked && me.modWorked) && fsr_view()) {
            fsrRan = true;
            fsr::Resources12 r;
            r.colour = me.colour.Get();
            r.depth = me.depth.Get();
            r.vectors = me.vectors.Get();
            r.output = me.output.Get();
            evaluated = fsr::evaluate12(l, me.view, r, e, result);
        }
        b[1].Transition = {me.output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        barrierOriginal(l, 1, &b[1]);
        prof::end(l, timedEvaluate, prof::kAaEvaluate);
        if (!evaluated) {
            char t[96];
            // (FSR not run: the mod's upscaler, which worked before, declined this view; FSR isn't swapped in for it)
            if (!fsrRan && asked && me.modWorked)
                return aa_refuse("the mod's upscaler declined this view (no FSR in its place once it worked)", in.eye);
            std::snprintf(t, sizeof(t), "%s (result 0x%08x)",
                          me.view ? "FSR's dispatch failed" : "the mod's upscaler declined and FSR has no context",
                          me.view ? result : fsrResult);
            return aa_refuse(t, in.eye);
        }
    }
    me.history.have = true;
    me.history.last = place;
    me.lastFrame = frameNow;
    ++aa.resets[reset];
    if (reset != kAaKeep) bump(kFocusAaResets);
    int handed = 0;
    if (oursPath) {  // into our texture's eye rect (the one the final pass we draw again reads)
        const uint32_t* rc = src[0].rect[in.eye];
        const D3D12_BOX box{0, 0, 0, rc[2], rc[3], 1};
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {in.oursOut, 0, in.oursState, D3D12_RESOURCE_STATE_COPY_DEST};
        D3D12_TEXTURE_COPY_LOCATION to{in.oursOut, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            from{me.output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        Own own;
        const uint64_t timedBack = timedHere ? prof::begin(in.list) : 0;
        barrierOriginal(in.list, 1, &b);
        copyRegionOriginal(in.list, &to, rc[0], rc[1], 0, &from, &box);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        barrierOriginal(in.list, 1, &b);
        prof::end(in.list, timedBack, prof::kAaHandBack);
        handed = 1;
    } else {
        handed = hand_back_as(in.list, in.gameOutput, in.eye, me.output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                              in.gameOutputState);
    }
    if (!handed) return aa_refuse("not handed back (the core's line above says why)", in.eye);
    bump(kFocusAa);
    const FocusAaBy by = focus_aa_by(strict, asked, upscaled, !upscaled);
    ++(by == kAaByMod ? aa.byMod : aa.byFsr)[in.eye];
    if (by == kAaByMod && !me.saidMod) {  // (also after an FSR line: the first frame the mod's upscaler did)
        me.saidMod = true;
        logf(
            "d3d12 multiview: focus aa: focus view %d done by the mod's upscaler for the first time (%ux%u, density "
            "%.2f x %.2f, exact states, handed back into slice 1 now)",
            in.eye, w, h, density[0], density[1]);
    }
    if (!me.said) {
        me.said = true;
        logf(
            "d3d12 multiview: focus aa: focus view %d anti-aliased by %s at %ux%u, native AA: colour fmt %d, "
            "depth "
            "fmt %d, vectors fmt %d -> RG16F x %.2f,%.2f (density %.2f x %.2f) plus the box's move; jitter told "
            "%.3f,%.3f (the eye's %.3f,%.3f x density); %s; output fmt %d %s%s",
            in.eye, upscaled ? "the mod's upscaler" : ("FSR (" + fsr::provider_in_use() + ")").c_str(), w, h,
            static_cast<int>(formats[0]), static_cast<int>(formats[1]), static_cast<int>(formats[2]), scale[0],
            scale[1], density[0], density[1], in.jitter[0] * density[0], in.jitter[1] * density[1], in.jitter[0],
            in.jitter[1], in.flags & kFocusAaHdr ? "HDR, FSR's own exposure" : "0..1 colour, exposure 1",
            static_cast<int>(formats[3]),
            oursPath      ? "put into our scene copy (what the final pass drawn again reads)"
            : handed == 1 ? "put into slice 1 of the game's output's room texture"
                          : "pending: read in place of the game's output by its next pass made again on slice 1",
            strict ? "; exact states only (the mod's upscaler asked for)" : "");
    }
    if (asked && !upscaled && say(kSayFocusAaDecline, 12))
        logf(
            "d3d12 multiview: focus aa: focus view %d: the mod's upscaler declined (its line says why): FSR this frame",
            in.eye);
    if (reset != kAaKeep && reset != kAaFirst && say(kSayFocusAaReset, 16))
        logf(
            "d3d12 multiview: focus aa: focus view %d history reset: %s (box moved %.1f,%.1f focus px; jump limit "
            "%u%%)",
            in.eye, kAaResetNames[reset], moved[0], moved[1], opts.focusAaJumpPercent);
    aa_tally_log();
    return handed;
}

}  // namespace simqvfr::mv12
