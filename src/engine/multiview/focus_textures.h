// What other files use from focus_textures.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"

namespace simqvfr::mv12 {
namespace impl {

struct Probe;  // (F1b's slice probe, below)
struct CullSetup;  // (focus culling, below)
void bury(ComPtr<ID3D12Resource> r);  // (below: let go after the frames that may use it)
void comp_forget_book(const void* t);  // (below: a focus texture's states booked by submitted lists forgotten)
extern std::atomic<bool> graveOpen;
constexpr D3D12_RESOURCE_STATES kCompRest = D3D12_RESOURCE_STATE_COMMON;
constexpr uint32_t kCompViews = 16;  // render target or depth views of one texture (formats and read-only flags)
struct Companion {
    ComPtr<ID3D12Resource> tex;
    ID3D12Resource* room = nullptr;  // (identity: the room it stands beside, of `roomGen`)
    uint64_t roomGen = 0;
    uint32_t w = 0, h = 0;  // the texture: two focus views side by side
    uint32_t samples = 1;   // its room's sample count (multisampled rooms: recon: ace/multiview-msaa)
    bool depth = false;
    uint64_t bytes = 0;
    bool hasClear = false;  // the room's optimized clear value (fast clears kept), when it was made with one
    D3D12_CLEAR_VALUE clear{};
    ComPtr<ID3D12DescriptorHeap> heap;  // its views (CPU only), made as the game's views of its room ask
    UINT step = 0;
    SRWLOCK lock = SRWLOCK_INIT;
    struct ViewAt {
        DXGI_FORMAT format;
        D3D12_DSV_FLAGS flags;
        uint32_t at;
    };
    std::vector<ViewAt> views;  // under lock
    std::atomic<bool> handed{false};  // a hand-back went into it (a set made again for a room keeps it: no new hold)
    ~Companion() {
        if (!tex) return;
        if (!graveOpen.load(std::memory_order_acquire)) return;  // (process exit: released with the process)
        // (also once the module ends: another file's global, destroyed before graveClose, can hold a retired set's last
        // reference, and the tables comp_forget_book and bury lock may be gone: log.h module_ending)
        if (module_ending()) return;
        comp_forget_book(tex.Get());  // (its address may be a game resource's next: no state of ours left there)
        bury(std::move(tex));
    }
};
extern std::atomic<uint32_t> compSetsAlive;
struct CompSet {
    CompSet() { compSetsAlive.fetch_add(1, std::memory_order_relaxed); }
    ~CompSet() { compSetsAlive.fetch_sub(1, std::memory_order_relaxed); }
    CompSet(const CompSet&) = delete;
    CompSet& operator=(const CompSet&) = delete;
    uint64_t epoch = 0;
    uint32_t focusW = 0, focusH = 0;  // one focus view as drawn
    uint32_t outW = 0, outH = 0;      // focus AA's output for one (as drawn at DLAA; larger below it)
    uint64_t bytes = 0;
    std::unordered_map<ID3D12Resource*, std::shared_ptr<Companion>> rooms;
    mutable std::atomic<uint32_t> lists{0};  // the game's lists holding it (ListState::compCounted)
};
extern SRWLOCK compLock;
extern std::shared_ptr<const CompSet> compActive;
extern std::atomic<uint64_t> slotEpoch[kFrames];
extern std::atomic<uint64_t> compBytesLive;
extern std::atomic<bool> compScaleOff;
inline void comp_scale_rows(float (&rows)[kRows * 4]) {
    if (compScaleOff.load(std::memory_order_relaxed)) rows[15] = rows[23] = 1.0f;
}
// The per-second line's counts.
enum CompSkip : uint8_t {
    kCompSkipNone,
    kCompSkipNoTexture,   // a room bound without its texture in the list's set (made after it: the next set has it)
    kCompSkipMip,         // a view of a mip past 0 (the texture has one)
    kCompSkipDepth,       // a depth target that isn't a room (its size isn't the texture's)
    kCompSkipNoView,      // no view of the texture made for that format (its view slots full, or a typeless format)
    kCompSkipSlot,        // its list's frame constants are gone from the ring (recorded across more than kFrames)
    kCompSkipNoFlagTwin,  // its focus-flag twin not ready (a draw can't be split without it)
    kCompSkipMaskSet,     // a mask's focus views written for another set than its table's (the eye mask that frame)
    kCompSkipMaskMsaa,    // a mask producer's depth fill under MSAA (never with a set: MSAA rooms keep slice 1)
    // Readers of the focus views not made for focus textures: skipped with a set in use (never slice 1's stale views)
    kCompSkipPost,         // a post pass made again: same coordinates, UVs from the atlas size in the game's constants
    kCompSkipFinal,        // the final pass made again (as a post pass), and the display tail captured for focus AA
    kCompSkipScene,        // the chain-off scene copy for the final pass
    kCompSkipFocusAa,      // focus AA's input copies (depth, vectors)
    kCompSkipUpscaler,     // the upscaler's focus input (focus_source) or hand-back (focus_hand_back, write_focus)
    kCompSkipDiag,         // the slice probe, the box-edge check
    kCompSkipMsaaResolve,  // the game's MSAA resolve recognised (never with a set: MSAA rooms keep slice 1)
    kCompSkips
};
constexpr const char* kCompSkipNames[kCompSkips] = {"none",
                                                    "a room without its focus texture",
                                                    "a view of a mip past 0",
                                                    "a depth target that isn't a room",
                                                    "no view of the focus texture",
                                                    "its list's frame constants gone",
                                                    "no focus-flag twin yet",
                                                    "a mask written for another set",
                                                    "a mask depth fill under MSAA",
                                                    "a post pass made again (UVs from the game's atlas-size constants)",
                                                    "the final pass made again or its display tail (UVs as a post "
                                                    "pass's)",
                                                    "the scene copy for the final pass",
                                                    "focus AA's input copies",
                                                    "the upscaler's focus input or hand-back",
                                                    "the slice probe or the box-edge check",
                                                    "the game's MSAA resolve"};
extern std::atomic<uint64_t> compDraws, compBinds, compCopies, compBarriers, compSkips[kCompSkips];
// All or nothing: a reader of the focus views that can't take the focus textures (the upscaler, focus AA) refuses them
// (`why`: static text, said once by comp_frame); every focus view then goes to slice 1 at its capped size until the
// asked size or the key changes. A refusal names the refusing list's set: comp_frame ignores one of a set no longer in
// use (a list, deferred list or job of an older set, a size change in between). The newest set's first refusal wins.
struct CompRefusal {
    const char* why = nullptr;
    uint64_t epoch = 0;
    uint32_t w = 0, h = 0;  // the set's focus size
};
extern std::mutex compRefuseLock;
extern CompRefusal compRefusal;
extern std::atomic<bool> compRefuseAnyEpoch;
extern std::atomic<bool> compAtlasVp;
inline void comp_refuse(const char* why, const CompSet* set) {
    if (!set) return;
    std::lock_guard<std::mutex> lock(compRefuseLock);
    if (compRefusal.why && compRefusal.epoch >= set->epoch) return;
    compRefusal = {why, set->epoch, set->focusW, set->focusH};
}
extern std::atomic<bool> compSourced, compHanded;
extern std::atomic<uint64_t> compSourcedFrame;
extern std::atomic<uint64_t> compHandedEpoch;
extern std::atomic<uint64_t> compHeldFrame;
extern std::atomic<bool> compHandHoldOff;
constexpr uint32_t kCompHoldFrames = 30;    // (as long as the refusal for no hand-back waits)
extern std::atomic<uint32_t> compNoHandNow;
extern std::atomic<uint32_t> compNoHandMs;
extern std::atomic<bool> compOldHand;
// (the tests' controls, each the rule before it: rooms of every size counted, no set kept when every texture is reused,
// past the guard with nothing new, the hold by the set's epoch alone, every dispatch counted as an MSAA skip, a room
// read only through a 2D view of its top mip)
enum : uint32_t {
    kCompOldCount = 1,
    kCompOldKeep = 2,
    kCompOldPast = 4,
    kCompOldHold = 8,
    kCompOldMsaaSkip = 16,
    kCompOldView = 32
};
extern std::atomic<uint32_t> compOldRooms;
inline bool comp_old(uint32_t bit) {
    return (compOldRooms.load(std::memory_order_relaxed) & bit) != 0;
}
extern std::atomic<uint64_t> compMakes;
extern std::atomic<uint64_t> compHolds;
// Whether `set` had a hand-back: into it, or into one of its textures under an earlier set (a room came or went).
inline bool comp_set_handed(const CompSet& set) {
    if (compHandedEpoch.load(std::memory_order_relaxed) == set.epoch) return true;
    if (comp_old(kCompOldHold)) return false;
    for (const auto& e : set.rooms)
        if (e.second->handed.load(std::memory_order_relaxed)) return true;
    return false;
}
inline void comp_skip(uint8_t why) {
    if (why >= kCompSkips) why = kCompSkipNoTexture;
    compSkips[why].fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint32_t> skipSaid{0};  // (each reason's first time, once a session)
    if (!(skipSaid.fetch_or(1u << why, std::memory_order_relaxed) & (1u << why)))
        logf("d3d12 multiview: focus textures: skipped: %s (first time; counted in the per-second line)",
             kCompSkipNames[why]);
}
bool comp_view(Companion& c, DXGI_FORMAT format, D3D12_DSV_FLAGS flags, D3D12_CPU_DESCRIPTOR_HANDLE& out);

// Focus groups (focus textures, [experiment] ace_multiview_focus_group, on unless 0): a pass's focus draws recorded in
// their list instead of drawn, then drawn after its eyes' draws in one bind of the focus textures' targets
// (group_flush), not a bind and a restore each. Each switch of targets costs the GPU ~5 us whatever the sizes.
// What they need is logged in order as the game sets it (GroupOp), from a snapshot at the group's first draw; anything
// a focus draw can't be moved across replays them first (GroupWhy). Never across lists or threads.
enum GroupWhy : uint8_t {
    kGrpTargets,    // render targets bound, a render pass begun or ended
    kGrpBarrier,    // a resource barrier (any kind)
    kGrpCopy,       // a copy (texture, buffer, resource, tiles, atomic)
    kGrpResolve,    // a resolve
    kGrpClear,      // a clear or a discard
    kGrpDispatch,   // a dispatch (compute, mesh, rays, a meta command or work graph, a dispatch ExecuteIndirect)
    kGrpDraw,       // a draw not grouped (one view, no twin, kept per draw: GroupKeep)
    kGrpQuery,      // a query begun, ended or resolved, or predication set
    kGrpHeaps,      // descriptor heaps set
    kGrpBundle,     // a bundle executed or ClearState (state we don't follow after it)
    kGrpImmediate,  // WriteBufferImmediate
    kGrpRaster,     // viewports, scissors, depth bounds, sample positions, view mask, shading rate, stream output
    kGrpOurs,       // our own work on the list (focus AA, a mask index copy, the projections' copy, a whole clear)
    kGrpClose,      // the list closed
    kGrpFull,       // the group's storage full
    kGrpVbHigh,     // vertex buffer slots 16-31 set (the shadow follows 0-15)
    kGrpWhys
};
constexpr const char* kGroupWhyNames[kGrpWhys] = {"targets",
                                                  "a barrier",
                                                  "a copy",
                                                  "a resolve",
                                                  "a clear",
                                                  "a dispatch",
                                                  "a draw not grouped",
                                                  "a query",
                                                  "heaps set",
                                                  "a bundle or ClearState",
                                                  "an immediate write",
                                                  "raster state not followed",
                                                  "our own work",
                                                  "the list's close",
                                                  "the group full",
                                                  "vertex buffer slots past 15"};
// Stereo draws of a list with a whole set drawn per draw as before, and why.
enum GroupKeep : uint8_t {
    kKeepOff,           // grouping off (the key, or the state hooks not in at the list's reset)
    kKeepRenderPass,    // inside a render pass
    kKeepTwoViewports,  // a widened flags pass with two viewports (its four bound around each focus draw)
    kKeepUav,           // its pipeline writes UAVs, or its shaders don't say
    kKeepStreamOut,     // stream output bound
    kKeepBroken,        // a bundle or ClearState earlier in the list (its state not followed since)
    kKeepIndirect,      // an ExecuteIndirect whose signature sets more than we follow (IndirectLayout::setsCut)
    kKeepIndirectRoot,  // an ExecuteIndirect whose signature was made for another root signature than the bound one
    kKeeps
};
constexpr const char* kGroupKeepNames[kKeeps] = {"grouping off",
                                                 "a render pass",
                                                 "two viewports",
                                                 "a UAV writer (or not known)",
                                                 "stream output",
                                                 "a bundle or ClearState before",
                                                 "an ExecuteIndirect setting state not followed",
                                                 "an ExecuteIndirect of another root signature"};
enum GroupOpKind : uint8_t {
    kGopRoot,
    kGopParam,
    kGopConsts,
    kGopTopology,
    kGopVb,
    kGopIb,
    kGopBlend,
    kGopStencil,
    kGopDraw
};
struct GroupOp {
    uint8_t kind = 0;
    uint8_t index = 0;  // root parameter, first vertex buffer slot
    uint16_t n = 0;     // the parameter's kind (kGopParam), constants, vertex buffers
    uint32_t at = 0;    // constants' offset, topology, stencil reference
    uint64_t v = 0;     // the value, or where its data is (words, views, draws)
};
struct GroupDraw {
    ID3D12PipelineState* pso = nullptr;  // the flag twin
    uint32_t cbvAt = UINT32_MAX, maskAt = UINT32_MAX;
    UINT64 cbv = 0, maskTable = 0;  // our constants and mask table as the focus draw had them (0: not set)
    uint8_t kind = 0;               // 0 DrawInstanced, 1 DrawIndexedInstanced, 2 ExecuteIndirect
    UINT a[4] = {};                 // the draw's arguments as the game gave them
    INT base = 0;
    ID3D12CommandSignature* sig = nullptr;
    ID3D12Resource *args = nullptr, *count = nullptr;
    UINT64 argOffset = 0, countOffset = 0;
    UINT max = 0;
    uint32_t vbMoved = 0, vbAt = 0;  // (focus culling's commands) slots moved for it: their views, then the bound ones
};
// Root parameter kinds as the shadow keeps them (1 table, 2 CBV, 3 SRV, 4 UAV, 5 constants).
enum : uint8_t { kParamNone, kParamTable, kParamCbv, kParamSrv, kParamUav, kParamConsts };
struct FocusGroup {
    bool on = false;       // latched at the reset (a set, the key, the state hooks in)
    bool broken = false;   // a bundle or ClearState: nothing recorded after it in this list
    uint8_t soMask = 0;    // stream output slots bound
    uint64_t hookGen = 0;  // the state hooks' generation at the reset (taken out since: nothing recorded)
    uint32_t draws = 0;    // recorded, not drawn yet
    std::vector<GroupOp> ops;
    std::vector<uint32_t> words;
    std::vector<D3D12_VERTEX_BUFFER_VIEW> vbViews;
    std::vector<D3D12_INDEX_BUFFER_VIEW> ibViews;
    std::vector<GroupDraw> recs;
    // The graphics root arguments as set in this list (the game's, and ours through the hooks), what else it set.
    uint8_t kind[64] = {};
    UINT64 val[64] = {};
    uint64_t set = 0;
    uint32_t vbSet = 0;
    bool topologySet = false, ibSet = false, blendSet = false, stencilSet = false;
};

// Live eyes' constants in one list (live_call): the plan of the pipeline last looked up, the copies of ours made in it
// (one per game address and parameter: the eyes' draws after the first bind it again), our buffer's state in it.
struct LiveConstsList {
    const void* pso = nullptr;
    ID3D12RootSignature* root = nullptr;
    uint64_t gen = 0;
    std::shared_ptr<const LivePlan> plan;
    struct Use {
        D3D12_GPU_VIRTUAL_ADDRESS src = 0, dst = 0;
        const LiveParam* param = nullptr;
        uint32_t rows = 0;  // (copied)
    };
    std::vector<Use> uses;
    std::vector<std::shared_ptr<const LivePlan>> plans;  // (the uses' parameters live in them)
    uint8_t state = 0;                                   // our buffer: 0 untouched (common), 1 UAV, 2 constants
    int type = -1;                                       // 0 a direct list, 1 a compute list (its own buffer)
};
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
    // Focus quality's jitter: the slots its focus draws used since its reset or its last trigger (bits), the last one
    uint32_t shiftSlots = 0, shiftLast = UINT32_MAX;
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
    // ... each table's heap generation (heapGen when it was set): a heap change leaves the tables set before it stale
    // (D3D12 drops a list's tables when its heaps change), so only those of the heaps bound now are put back.
    uint32_t gfxTableGen[64] = {}, computeTableGen[64] = {};
    uint32_t heapGen = 0;  // grows when the list's descriptor heaps change (heapsHook)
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
    // (live eyes) a swapchain image bound as the first render target: its draws record the region it is written with
    ID3D12Resource* chainTarget = nullptr;
    // (live eyes asked) the same, apart from the mirror fix: a draw into it by a launch-size list clears its live tag
    ID3D12Resource* tagTarget = nullptr;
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
        bool gameFsr = false;  // the game's own FSR dispatch (kFocusAaGameFsr): its told vector scale below
        float scale[2] = {1, 1};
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
    // ... and the subresources in a split barrier begun and not ended (no known state: record_transition)
    std::set<std::pair<ID3D12Resource*, UINT>> splitOpen;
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
    // The first render target bound when it isn't a room (rooms off, or refused): its width, for a quarter-width
    // stereo pair widened all the same (quarter_target_width).
    ID3D12Resource* plainTarget = nullptr;
    uint64_t plainTargetWidth = 0;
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
    // Focus textures: the set in use at the reset (null: slice 1), its epoch and the frame slot then (the constants and
    // geometry its focus draws use when a later slot was made for another set); the bound pass's focus texture views
    // (rtSecond / dsSecond hold them) or why it has none (CompSkip); their targets bound now in place of the rooms (the
    // rooms' put back before the next draw); each texture's state in this list (kCompRest when not in it).
    std::shared_ptr<const CompSet> comp;
    uint64_t compEpoch = 0;
    uint32_t compSlot = 0;
    uint8_t compMiss = 0;
    bool compBound = false;
    Companion* compRt[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    Companion* compDs = nullptr;
    std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> compStates;
    // `comp` counted in its set's `lists` (taken at a reset); the set let go at its submission after the list used it
    // (executed again without a reset: counted, comp_submitted), and which one it was.
    bool compCounted = false, compLetGo = false;
    std::weak_ptr<const CompSet> compWas;
    // Focus culling's split (latched at the reset: a doubling list while focus culling is on): every stereo draw drawn
    // by the game's pipeline for the eyes, then by its focus-flag twin for the focus views; the last draw's flag twin.
    bool split = false;
    ID3D12PipelineState* splitTwin = nullptr;
    // (texture detail per view, latched with split) the eyes drawn by the focus-flag twin too, its flag-0 constants
    bool splitEyesTwin = false;
    // A widened flags pass bound now (its quarter-width pair widened), and this draw split for it outside a split list
    // (ace_multiview_flags_eyes_game: the eyes by the game's pipeline, the focus views by the flag twin).
    bool flagsPass = false, flagsSplit = false;
    bool flagsTwinRecord = false, flagsFlagRefused = false;  // (before_draw's look at its twin: flags_tally)
    // The spray ghost (ace_multiview_ghost_*): a widened flags pass bound with two viewports, its focus draws given four
    // around them (ace_multiview_flags_two_viewports); the draws in the pass so far and this list's flags draws (the
    // probe); the pipeline last looked up as a flags reader.
    bool flagsTwoVp = false;
    uint32_t ghostPassDraws = 0, ghostFlagsDraws = 0;
    ID3D12PipelineState* ghostPso = nullptr;
    bool ghostReader = false;
    // (the probe's frame marker: the marker room's whole clears in this recording; the bisect's slice-1 phase latched)
    uint32_t ghostMarkers = 0;
    bool ghostNoSlice1 = false;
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
    // Focus groups: the pass's focus draws recorded, not drawn yet; the split twin's UAV writes (1, 0, -1 not known).
    FocusGroup grp;
    int splitTwinUav = -1;
    bool splitTwinVolume = false;
    bool fogParticipant = false;
    uint32_t fogLane = UINT32_MAX;  // retained until the list is successfully reset
    bool splitTwinSky = false;  // (the sky eye fix) its flag twin remaps sky reads: the eyes drawn by it too
    // Live eyes (live_list): the region latched at the list's first use (one region a list); whether the viewports
    // bound now are scaled; the game's own target handles of a room pass, cleared outside the region at its first draw.
    LiveEyes live{};
    bool liveLatched = false, liveScaled = false, liveClearDue = false;
    UINT liveRtN = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE liveRt[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT] = {}, liveDs{};
    bool liveDsSet = false;
    std::unique_ptr<LiveConstsList> liveK;  // (live eyes' constants: made at the list's first patched call)
    // (live eyes) the rooms the dispatch now running writes through its UAVs, and each one's mip (post_prepare)
    ID3D12Resource* liveUav[8] = {};
    UINT liveUavMip[8] = {};
    uint32_t liveUavN = 0;
    // (live eyes) what the dispatch now running writes through its tables (post_prepare), for the line naming a
    // pass with no rule
    const void* liveWrote[6] = {};
    uint32_t liveWroteN = 0;
    // (... and what it reads: a room among them, all of its tables recorded and bounded; the first few for the line)
    const void* liveRead[6] = {};
    uint32_t liveReadN = 0;
    bool liveReadRoom = false, liveReadsKnown = false;
    // (live eyes) the mod's scopes open on this list: the game's upscaler call recording now (live_upscaler_scope)
    uint32_t liveUpscaler = 0;
    // (live eyes, kLiveMipFiner) the levels finer this list's metering pass reads at: the FINER ops' k after it
    uint32_t liveFinerK = 0;
    bool liveFinerRan = false;  // (its metering pass was judged on this list, whatever its k)
    // (live eyes) an eye texture the game's copy now running writes the region into: its outside cleared after it
    ID3D12Resource* liveEyeTex = nullptr;
};
// A table record set under the list's heaps bound now (its generation the list's): one of earlier heaps is stale. The
// tests' switch puts back every record, as before.
extern std::atomic<bool> staleTablesForTests;
extern std::atomic<uint64_t> staleTablesSkipped;  // (the tests': records not put back as stale)
inline bool table_current(const ListState& s, uint32_t gen) {
    if (gen == s.heapGen || staleTablesForTests.load(std::memory_order_relaxed)) return true;
    staleTablesSkipped.fetch_add(1, std::memory_order_relaxed);
    return false;
}
// A focus draw's slot, kept by its list (counted for an image once the list is submitted: note_submitted).
inline void shift_slot_used(ListState& s, uint32_t slot) {
    if (!shiftWatchOn.load(std::memory_order_relaxed) || slot >= kFrames) return;
    s.shiftSlots |= 1u << slot;
    s.shiftLast = slot;
}
enum CullEventKind : uint8_t { kEvWhole, kEvNotWhole, kEvUse };
extern SRWLOCK listLock;
extern std::unordered_map<List*, std::unique_ptr<ListState>> lists;
extern thread_local List* lastList;
extern thread_local ListState* lastState;

// `list` wrote room `r`: focus_aa's deferred work refuses an input written after its trigger. Only while focus_aa's
// triggers run. Past 4096 writes the list is marked (its work refused, never a partial record) and that logged once.
inline void note_any_write(ListState& s, ID3D12Resource* r) {  // (focus_aa: a texture this list wrote, as far as seen)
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
inline void note_plain_targets(ListState& s) {  // (a draw into the bound targets that aren't rooms)
    for (uint32_t i = 0; i < s.plainTargetsN; ++i) note_any_write(s, s.plainTargets[i]);
}
extern thread_local List* recentList[8];
extern thread_local ListState* recentState[8];
inline ListState& state_of(List* l) {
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
extern SRWLOCK stereoLock;
extern std::unordered_map<int, StereoWrite> stereoWrites;
inline void note_stereo_write(ID3D12Resource* r) {
    Room room{};
    if (!room_of(r, &room)) return;
    AcquireSRWLockExclusive(&stereoLock);
    stereoWrites[static_cast<int>(room.format)] = {r, frames.load(std::memory_order_relaxed)};
    ReleaseSRWLockExclusive(&stereoLock);
}
inline void flush_writes(ListState& s) {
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
inline void note_draw(ListState& s, bool keptSingle) {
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
extern std::atomic<int> ghostPhase;  // (the ghost bisect's phase now, below)
// Slice 1 kept by this list's copies, resolves, clears and fills: not in the GPU profile's P2 nor the ghost bisect's
// slice-1 phase (both latched at the list's reset).
inline bool slice1_kept(const ListState& s) {
    return !prof::phase_eyes_only(s.profPhase) && !s.ghostNoSlice1;
}
// Focus textures: the texture of `room` in the list's set (null: slice 1, or none for it: CompSkip).
inline Companion* comp_of(const ListState& s, ID3D12Resource* room) {
    if (!s.comp || !room) return nullptr;
    const auto it = s.comp->rooms.find(room);
    if (it == s.comp->rooms.end()) return nullptr;
    Room info;  // (a room made again at the same address since the set: not its texture)
    return room_of(room, &info) && info.generation == it->second->roomGen ? it->second.get() : nullptr;
}
inline D3D12_RESOURCE_STATES& comp_state(ListState& s, ID3D12Resource* t) {
    for (auto& e : s.compStates)
        if (e.first == t) return e.second;
    s.compStates.emplace_back(t, kCompRest);
    return s.compStates.back().second;
}
void comp_move(List* l, ListState& s, ID3D12Resource* t, D3D12_RESOURCE_STATES after,
               D3D12_RESOURCE_BARRIER_FLAGS flags = D3D12_RESOURCE_BARRIER_FLAG_NONE);
// ... into a state our use of it needs: a read state it holds already (no write bit in it) is kept.
inline void comp_need(List* l, ListState& s, Companion& c, D3D12_RESOURCE_STATES want) {
    const D3D12_RESOURCE_STATES cur = comp_state(s, c.tex.Get());
    if (cur == want || (!write_state(want) && !write_state(cur) && (cur & want) == want && cur != kCompRest)) return;
    comp_move(l, s, c.tex.Get(), want);
}
// Every texture this list moved, back to kCompRest (at its close).
inline void comp_close(List* l, ListState& s) {
    for (auto& e : s.compStates)
        if (e.second != kCompRest) comp_move(l, s, e.first, kCompRest);
}
extern std::atomic<bool> compKeepListSets;
extern std::atomic<uint64_t> compReexecuted;
inline bool comp_used(const ListState& s) {
    return !s.compStates.empty() || s.compBound;
}
inline void comp_take(ListState& s, std::shared_ptr<const CompSet> set) {
    s.comp = std::move(set);
    s.compCounted = s.comp != nullptr;
    if (s.comp) s.comp->lists.fetch_add(1, std::memory_order_relaxed);
}
// The list's set out of it (the caller lets it go outside its locks: its textures' destructors take others).
inline std::shared_ptr<const CompSet> comp_let_go(ListState& s) {
    if (s.compCounted && s.comp) s.comp->lists.fetch_sub(1, std::memory_order_relaxed);
    s.compCounted = false;
    return std::exchange(s.comp, nullptr);
}
// The frame slot a list's focus draws read: the one now, unless it was made for another set than the list's (its own
// slot from its reset then; UINT32_MAX when that is gone from the ring). Without the key: the one now, as before.
inline uint32_t list_slot(const ListState& s) {
    const uint32_t now = frameSlot.load(std::memory_order_acquire);
    if (!opts.focusTextures || slotEpoch[now].load(std::memory_order_relaxed) == s.compEpoch) return now;
    return slotEpoch[s.compSlot].load(std::memory_order_relaxed) == s.compEpoch ? s.compSlot : UINT32_MAX;
}
bool geometry_now(Geometry& g);
// The geometry its focus draws are made with (list_slot's; without the key the latest, as before).
inline bool list_geometry(const ListState& s, Geometry& g) {
    if (!opts.focusTextures) return geometry_now(g);
    if (!geometryKnown.load(std::memory_order_acquire)) return false;
    const uint32_t slot = list_slot(s);
    if (slot == UINT32_MAX) return false;
    AcquireSRWLockShared(&geometryLock);
    g = slotGeometry[slot];
    ReleaseSRWLockShared(&geometryLock);
    return g.focusW && g.focusH;
}

}  // namespace impl
}  // namespace simqvfr::mv12
