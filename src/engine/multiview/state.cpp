// The service's globals that have a constructor or a destructor, all defined here in the order the one file had
// them: they are made and destroyed in that order, whichever file uses them. Each is declared in its topic's header.
#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/draw_binds.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/ghost_probe.h"
#include "engine/multiview/ghost_audit.h"
#include "engine/multiview/instance_doubling.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/mask_producers.h"
#include "engine/multiview/mask_scaled.h"
#include "engine/multiview/slice1_fresh.h"
#include "engine/multiview/msaa_resolve.h"
#include "engine/multiview/final_pass.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/deferred_camera.h"
#include "engine/multiview/deferred_submit.h"
#include "engine/multiview/start.h"
#include "engine/multiview/focus_frame.h"
#include "engine/multiview/frame.h"
#include "engine/multiview/api_debug.h"
#include "engine/multiview/focus_aa.h"
#include "engine/multiview/framegen.h"

namespace simqvfr::mv12 {
namespace impl {


Options opts;
std::mutex refusedLock;
std::string refusedWhy;  // under refusedLock
std::unordered_map<ID3D12Resource*, Room> rooms;  // under roomLock; no reference held (the sentinel drops it)
std::unordered_map<ID3D12Resource*, SliceWrites> freshness;       // under freshLock
std::unordered_map<ID3D12Resource*, ID3D12Resource*> copiedFrom;  // under freshLock
PassGraph graph;  // under graphLock
std::unordered_map<ID3D12RootSignature*, uint32_t> roots;  // our parameter's index
std::unordered_map<ID3D12RootSignature*, uint32_t> rootMasks;  // focus screen masks: our table's index (under rootLock)
std::unordered_map<ID3D12PipelineState*, std::shared_ptr<Twin>> twins;  // the game's pipeline -> its twin
std::unordered_map<ID3D12PipelineState*, std::pair<uint64_t, uint64_t>> vsHashes;  // census: VS / PS containers' hashes
std::unordered_map<ID3D12PipelineState*, PipeKind> pipeKinds;
std::unordered_map<SIZE_T, View> views;  // the game's RTV / DSV handle -> ours
ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
std::unordered_map<SIZE_T, uint32_t> rtvSlotOf, dsvSlotOf;
ComPtr<ID3D12Resource> constants;
Geometry geometry;  // under geometryLock
Geometry slotGeometry[kFrames];  // under geometryLock: what each ring slot's constants were written from (kFrames)
FocusJitterWatch jitterWatch;              // under aa.lock (focus_jitter_check)
std::mutex shiftWatchLock;
FocusShiftWatch shiftWatch;              // under shiftWatchLock
ShiftSlotsSubmitted shiftSubmitted;      // under shiftWatchLock
DescClass descClasses[4];
std::unordered_map<HMODULE, bool> callerIsRuntime;
ComPtr<IDXGIAdapter3> memoryAdapter;  // under memoryLock: the game's adapter (its LUID), found at the first query
VramGuard vramGuard;                                        // (vram_frame's thread only)
std::unordered_map<const void*, Created> created;             // under createdLock
std::unordered_set<const void*> enhancedNamed;                // textures an enhanced barrier named (createdLock)
std::vector<ViewRec> pool(1);                      // id 0: nothing recorded
std::unordered_map<uint64_t, uint32_t> poolIndex;  // the record's bytes' hash -> id
std::vector<std::shared_ptr<HeapRec>> recHeaps;  // by CPU start
std::unordered_set<ID3D12Resource*> live;
std::unordered_map<ID3D12RootSignature*, std::shared_ptr<const RootShape>> rootShapes;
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
// (Options::widenQuarterStereo) every RTV of a texture that isn't a room, by its CPU handle: its texture and width, so a
// quarter-width stereo pair into it is widened like a room's. Under plainLock.
std::unordered_map<SIZE_T, PlainRtv> widthRtvs;
std::unordered_map<ID3D12Resource*, const void*> chainOf;       // under chainLock (no reference: the chain holds them)
std::unordered_map<const void*, SubmittedLayout> submittedNow;  // under chainLock: last xrEndFrame's, by chain
std::unordered_map<ID3D12PipelineState*, std::unique_ptr<PerEye>> perEyes;
std::mutex jobMutex;
std::condition_variable jobWake;
std::deque<Job> jobs;
std::unordered_map<const void*, Velocity> velocityOf;  // the game's pipeline -> its vectors' encoding
std::mutex velocityCacheLock;
std::unordered_map<uint64_t, dxil::VelocityEncoding> velocityCache;  // by the pixel shader's hash
// A twin made (or refused): a stereo one is no longer pending, and a game thread waiting for it (twin_now) goes on.
std::mutex twinReadyLock;
std::condition_variable twinReady;
std::unordered_set<uint64_t> perEyeSaid;
std::unordered_map<ID3D12PipelineState*, std::array<uint32_t, 3>> computeThreads;
std::unordered_map<const void*, std::shared_ptr<const PackingPass>> packingOf;  // pso -> its encoding (found ones)
std::mutex packingQueueLock;
std::condition_variable packingWake;
std::deque<PackingWork> packingQueue;
std::unordered_map<uint64_t, std::shared_ptr<const PackingPass>> packingCache;  // by hash (null: not one)
std::unordered_map<const void*, std::shared_ptr<const AoPipe>> aoPipes;  // under aoPipeLock
std::unordered_map<uint64_t, std::shared_ptr<const AoPipe>> maskComputeSeen;  // by the shader's hash (null: not one)
std::unordered_map<const void*, std::shared_ptr<const std::vector<uint8_t>>> compPs;  // under compPsLock
std::unordered_map<const void*, std::shared_ptr<const CompGuard>> compGuards;         // under compPsLock
std::unordered_map<const void*, std::shared_ptr<const MsaaPipe>> msaaPipes;  // under msaaPipeLock
std::unordered_map<uint64_t, std::shared_ptr<const MsaaPipe>> msaaSeen;      // by hash (packingQueueLock)
PackingCapture packingCapture;
std::shared_ptr<const CompSet> compActive;      // the set in use (null: slice 1)
std::mutex compRefuseLock;
std::unordered_map<List*, std::unique_ptr<ListState>> lists;
std::unordered_map<int, StereoWrite> stereoWrites;  // under stereoLock, by format
LiveEyesState liveState;  // under liveStateLock: the last frame's (live_eyes_state)
std::unordered_map<const void*, LiveCleared> liveClearedRooms;  // room -> the generation and region last cleared
std::shared_ptr<const std::vector<LiveRule>> liveRules;  // (under liveRulesLock)
std::unordered_map<const void*, LivePipe> livePipes;
std::mutex liveGpuLock;
ComPtr<ID3D12Resource> livePatchBuf[2];
ComPtr<ID3D12RootSignature> livePatchRoot;
ComPtr<ID3D12PipelineState> livePatchPso;
std::shared_ptr<HeapRec> livePatchRing[2];  // (each buffer's slots: only its ring and lock are used)

// Shaders' bytecode by hash, one copy each (pipelines share their shaders), kept for the life of the process: only
// those a rule patches (a few hundred of a game's), read for the size their reflection declares (live_declared_rows).
std::mutex liveCodeLock;
std::unordered_map<uint64_t, std::shared_ptr<const std::vector<uint8_t>>> liveCode;
// The rows a shader's reflection declares for a cbuffer (its disassembly read once per shader; 0: not known: no
// bytecode kept, no dxcompiler, not found). The disassembly costs 1.4 ms median, 7 ms p90, 34 ms at most a shader on
// ACE's own containers: done on a worker when the pipeline is made (live_declared_queue), the render thread's first
// call that needs it finds it ready; only one the worker hasn't reached yet is read there (counted, said).
std::mutex liveDeclaredLock;
std::unordered_map<uint64_t, uint32_t> liveDeclared;  // (hash ^ cbuffer key) -> rows
std::mutex liveDeclQueueLock;
std::condition_variable liveDeclWake;
std::deque<LiveDeclWork> liveDeclQueue;
std::map<D3D12_GPU_VIRTUAL_ADDRESS, LiveBuf> liveBufs;  // (under liveBufLock)
std::mutex liveZeroLock;
ComPtr<ID3D12Resource> liveZero;
std::unordered_map<LiveUavKey, LiveCleared, LiveUavKeyHash> liveUavCleared;  // (under liveClearLock)
QueueFence queueFences[DescriptorRing::kQueues];
std::unordered_map<ID3D12PipelineState*, CensusEntry> census;  // this second's
std::unordered_map<ID3D12PipelineState*, RoomDrawEntry> roomCensus;
std::unordered_set<uint64_t> censusSeen;  // (pipeline, root signature) pairs scanned this session
std::unordered_map<ID3D12PipelineState*, PassEntry> passCensus;
std::unordered_map<std::string, CopyEntry> copyCensus;
// Slots another hook took after ours (found so when ours go out): ours stays in under it as a pass-through, since
// writing our original back would remove the other's hook; going in again then leaves the slot as it is (patching over
// the other's would make it call itself).
std::vector<std::pair<void**, size_t>> slotsLeftIn;
HeapClass heapClasses[4];
std::unordered_map<ID3D12DescriptorHeap*, UINT> grownHeaps;  // a grown heap -> our tail's slots
FlagsRoomList flagsRooms;  // under flagsLock (a released room forgotten: forget_flags_room)
std::mutex ghostLogLock;
std::vector<GhostRoomLog> ghostRooms;  // (ghostLogLock)
std::unordered_set<const void*> flagsChecked;  // (flagsReadLock) pipelines looked at
std::unordered_set<const void*> flagsReaders;  // (flagsReadLock) ... those that read a flags room (the ghost probe's)
Debug debug;
GraveClose graveClose;
ComPtr<ID3D12Device> device;
ComPtr<ID3D12CommandQueue> queue;
FocusCull fc;
std::unordered_map<ID3D12Resource*, uint64_t> tallies;
std::unordered_map<ID3D12Resource*, uint64_t> talliesLast;  // (under tallyLock) last frame's: the scene candidates
SliceDrawn slice1Drawn;  // (under tallyLock) rooms whose slice 1 holds the focus views (scene_composite's inputs)
Post post;
// The look our deferred redraw publishes below DLAA (up_fallback_step): one line when it changes.
std::mutex upLookLock;
UpFallback upFallback;
std::mutex roleLock;
RoleCopy roleCopy[3];  // [1] depth, [2] vectors (under roleLock)
DepthCheck depthCheck;
MsaaFocus msaaF;
std::mutex tailOursLock;
std::unordered_map<const void*, TailOurs> tailOurs;                            // by the game's texture (tailOursLock)
std::vector<std::pair<uint64_t, ComPtr<ID3D12DescriptorHeap>>> tailHeapGrave;  // (tailOursLock)
std::mutex projLock;
std::unordered_map<uint64_t, std::shared_ptr<const dxil::ProjectionPair>> projOfVs;  // by the VS container's hash

ProjCap proj;
std::mutex aaJobLock;
std::vector<AaJob> aaJobs;  // under aaJobLock

// Why focus views weren't done, by reason (every exit of the triggers and of focus_aa counts here: the say-limited
// lines stop after a few, this doesn't); printed and cleared once a second with the trigger sites.
std::mutex aaWhyLock;
std::vector<std::pair<std::string, uint64_t>> aaWhy;  // under aaWhyLock (a handful of reasons)
std::mutex ghostLock;
GhostWindow ghostWin;  // (ghostLock; the worker's alone in state 3)
ComPtr<ID3D12Resource> ghostCopyTex;          // R32F, a depth's slice 0 copied whole (COPY_DEST at rest)
ComPtr<ID3D12Resource> ghostDepthTex;         // R32F UAV, the region written by our depth compute (COPY_SOURCE at rest)
ComPtr<ID3D12Resource> ghostRowsBuf;          // the packing rows (UNORDERED_ACCESS at rest)
ComPtr<ID3D12RootSignature> ghostDepthRoot;
ComPtr<ID3D12PipelineState> ghostDepthPso[2];  // single-sample, multisampled
std::mutex ghostAuditLock;
std::unordered_map<const void*, uint64_t> ghostSlice0Of;  // a room -> our writes to its slice 0 (session)
std::unordered_set<const void*> ghostTemporalTex;  // (ghostAuditLock) textures a temporal pass reads or writes
// A draw: the flags draws noted (the clears' order), the frame's reader found, and a widened flags pass's whole clear
// at its first draw (ace_multiview_flags_whole_clear: the room and its depth room, both slices, once a frame each; the
// game's own clear values where seen, else 0).
std::unordered_map<const void*, uint64_t> wholeClearedFrame;  // (ghostLogLock) a room -> frames + 1 cleared in
std::unordered_map<ID3D12CommandSignature*, IndirectLayout> signatures;  // by address (made again there: overwritten)
ArgRing argRing;
ArgBatchPass argBatch;
std::unordered_set<uint64_t> refitSaid;
std::mutex maskLock;
std::map<int, MaskKey> maskKeys;                             // by table slot (maskLock)
std::unordered_map<ID3D12Resource*, Produced> maskProduced;
std::vector<TableEntry> maskTables;  // (maskLock)
MaskCap mcap;

std::mutex aoLinesLock;
std::deque<std::string> aoLines;  // the last lines (the tests read them)
std::mutex aoCapLock;  // the two below
AoCap aoCaps[2];       // a direct list's, a compute list's
std::mutex aaTraceLock;
std::unordered_map<uint64_t, std::string> aaTraceBytes;     // (aaTraceLock) CS containers by their FNV-1a
std::unordered_set<uint64_t> aaTraceSaved;                  // (aaTraceLock) saved or said not kept
std::unordered_set<const void*> aaTraceNamed, aaTraceDone;  // (aaTraceLock) named by the trace; said at a dispatch
std::mutex aoLock;
std::vector<AoCount> aoCounts;  // (aoLock) at most kAoCounts
std::set<std::pair<uint64_t, uint64_t>> producerShaders;  // (producerShadersLock)
MaskMsDepth maskMs;
std::mutex maskOursLock;
std::unordered_map<ID3D12Resource*, MaskOurs> maskOurs;  // by the game's mask texture (maskOursLock)
std::vector<std::pair<uint64_t, ComPtr<ID3D12DescriptorHeap>>> maskHeapGrave;  // (maskOursLock) released then
std::unordered_set<ID3D12Resource*> maskNamed;  // textures a read index named lately (maskLock): the masks in use
std::unordered_set<ID3D12Resource*> maskEverNamed;                // (maskForgetLock) named by a read value
std::vector<std::pair<ID3D12Resource*, const char*>> maskForget;  // (maskForgetLock) released or made again since
// (maskLock) each dropped address and the frame (+1) it was dropped at: a read copied before then names the old texture
std::unordered_map<ID3D12Resource*, uint64_t> maskForgotAt;
std::unordered_map<uint64_t, uint64_t> chainSaid;  // under chainLock2
std::unordered_set<uint64_t> fillSaid;
std::unordered_map<ID3D12Resource*, Lineage> lineage;  // a texture outside the room -> the room texture it came from
std::mutex handLock;
std::vector<HandBack> pendingHands;
// A UAV of the game's in the resolve's tables other than its output (ACE's 1x1 exposure texture, also read as an SRV):
// a 1x1 texture of ours of its format stands in, made in the UAV state and never moved, so our focus dispatches never
// write the game's. One per format, kept for the session. False with why: not a 2D texture's UAV, or no typed format.
std::mutex scratchLock;
std::map<DXGI_FORMAT, ComPtr<ID3D12Resource>> scratchUavs;  // (scratchLock)
std::unordered_set<const char*> checkSaid;
std::vector<FinalCapture> aaFinals;  // under aaJobLock
std::vector<FinalCapture> aaTails;   // under aaJobLock: display tail passes until their final pass takes them
std::mutex aaRootSaidLock;
std::vector<const void*> aaRootSaid;  // root signatures whose shape was logged (once each)
std::map<std::pair<ID3D12Resource*, UINT>, ClosedState> closedStates;
std::unordered_map<const void*, const void*> listQueue;  // a list -> the queue it was last submitted on (closedLock)
// Each queue's book of the room textures' states its submitted lists left (StateBook; under closedLock), and the book
// our deferred list is recorded against (aa_deferred: focus_source and hand_back_as read it for that list).
std::unordered_map<const void*, StateBook> queueBooks;
std::unordered_map<const void*, const void*> roomLastQueue;  // a room -> the queue of the list that moved it last
std::unordered_map<const void*, uint64_t>
    roomWriteSeq;  // a room -> the last submission whose list wrote it (closedLock)
std::unordered_map<const void*, uint64_t> roomStateSeq;  // a room -> the last submission whose list moved it (closedLock)
// By queue; another device behind the same address (a new session) gets a new ring, the old one freed once its fence
// passed its last list. No fixed number of queues.
std::unordered_map<const void*, std::shared_ptr<DeferredRing>> deferredRings;
std::vector<std::shared_ptr<DeferredRing>> deferredGraveyard;  // (under deferredRingsLock)
std::mutex deferredRingsLock;
// The deferred list's last submission: debug_image waits for it on the session's queue when it went on another.
std::mutex deferredLastLock;
ComPtr<ID3D12Fence> deferredLastFence;  // (under deferredLastLock)
CameraGpu cam;
std::mutex camLock;
// The game's exposure (the mod's trigger named it) copied into a 1x1 of ours in our deferred list, from the state the
// queue's book holds (the never-moved rule too); not exact: none (the mod's upscaler then declines: no guessed one).
ComPtr<ID3D12Resource> aaExposure[2];

std::mutex submitLocksLock;
// (recursive: a mod's upscaler inside our deferred list may submit its own work on that queue through this hook)
std::unordered_map<const void*, std::unique_ptr<std::recursive_mutex>> submitLocks;  // (never freed: a few queues)

}  // namespace impl

// All or none (DoublingMode), decided at each xrEndFrame for the lists reset from then on.
DoublingMode mode;

// The coverage gate (CoverageGate): last frame's stereo draws into the room targets doubled against those that weren't
// (a list latched off, a blocker, an ExecuteIndirect left alone): 100% by default, the focus views on only from frames
// whose every stereo draw drew them.
CoverageGate gate{1.0};
FocusTexturesPlan compPlan;
std::shared_ptr<const CompSet> compNow;  // what frame() last published (compActive's value)
std::weak_ptr<const CompSet> compFreedWatch;  // the set let go for a failed larger one, until nothing holds it
std::vector<CompRetired> compRetired;
std::atomic<uint8_t> upGateHold{static_cast<uint8_t>(UpGateHold::kSettling)};  // (the menu's why: UpGateHold)
std::atomic<uint8_t> upStateOff{static_cast<uint8_t>(UpscaleOff::kDlaaAsked)};
// Focus quality's gate now (the frame thread): below DLAA only while both eyes' focus AA runs; one line when it changes.
UpscaleGate upGate;

// Live eyes, each frame, in two steps around comp_frame: live_ask (before) takes the share asked once it has settled and
// the holds known then, and says whether the region wants focus textures (liveWantsSet, comp_frame's input); live_frame
// (after) decides the region with the set comp_frame left in use this frame (one made or dropped this frame counts),
// into the geometry this frame's lists take and the focus image is tagged with (drawn_eye_region).
LiveSettle liveSettle;
LiveHold liveHoldNow = LiveHold::kNone;
std::unordered_map<ID3D12Resource*, std::pair<ComPtr<ID3D12Resource>, D3D12_RESOURCE_DESC>> copyStages;

namespace impl {

FocusAa aa;
// The mod's upscaler (set_focus_upscaler), called under aa.lock.
FocusUpscaleFn upscaler = nullptr;
Fg fg;

}  // namespace impl
}  // namespace simqvfr::mv12
