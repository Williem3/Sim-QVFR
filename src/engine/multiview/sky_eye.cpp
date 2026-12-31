#include "engine/multiview/fog_ticket.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/native_fog.h"
// The sky's shared ray grid against both eyes (sky_eye.h). A compute pass that writes a grid of view rays and a stereo
// sky that reads its map at each eye's own screen UV are found by structure (dxil_sky.h) on the workers. Once a frame
// a dispatch of ours copies the grid's rows (at its dispatch) and both eyes' projection rows (at a sky draw) out of
// the game's root constant buffers by address into our buffer, then into our readback buffer (never a Map of the
// game's upload memory: AMD's write-combined rule). Read kSkyLag frames later (a stamp says each copy landed), the
// grid is measured against each eye (logic_sky_eye.h). ACE also samples the volume producers and readers to
// qualify a private right-eye grid. Its index stays disabled until submission proves the writer runs first.
#include "engine/multiview/sky_eye.h"
#include "engine/multiview/fog_tail.h"

#include "engine/multiview/resource_guard.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/census.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/logic_sky_eye.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/twins.h"
#include "engine/dxil_rewrite.h"
#include "engine/dxil_sky.h"

#include <d3dcompiler.h>

#include <cmath>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace simqvfr::mv12 {
namespace impl {

std::atomic<uint32_t> skyGridsN{0}, skyDrawsN{0}, skyFogsN{0}, skyDerivedN{0}, skyRuledN{0};
std::atomic<bool> skySlot[kFrames];  // (each frame slot's rows: a remap in force for either eye)
extern SRWLOCK liveBufLock;          // (live_consts.cpp: the game's buffers as made, while live eyes are on)
std::atomic<bool> skyLog{false};
std::atomic<uint64_t> skyCopies{0};
// [experiment] ace_multiview_sky_eye_fix: as now (live), and as at launch (the measuring and the twins' rule then).
std::atomic<bool> skyFix{false};
std::atomic<int> skyFixAtLaunch{-1};  // (-1: not set yet)
std::atomic<bool> skyRemapping{false};
// [experiment] ace_multiview_sky_own_map: as now (live), and as at launch (the twins' lookup then).
std::atomic<bool> skyOwn{false};
std::atomic<int> skyOwnAtLaunch{-1};
std::atomic<const char*> skyOwnFrom{"set in the ini"};  // (where its value came from: the lines')
std::atomic<bool> ownInRows{false};  // (the rows sky_eye_rows wrote last hold the own map's pairs)
std::atomic<bool> volumeGame{false};
bool volume_rule_asked() {
    return volumeGame.load(std::memory_order_relaxed) && sky_own_rule_asked();
}
bool sky_own_rule_asked() {
    return skyOwnAtLaunch.load(std::memory_order_relaxed) == 1;
}
// (the state log: the sky's maps' states, lists and route; ace_multiview_sky_eye_log or the own map asked)
bool state_log_on() {
    return skyLog.load(std::memory_order_relaxed) || sky_own_rule_asked();
}
std::atomic<List*> skyRouteFor{nullptr}, skyFlushFor{nullptr};
std::atomic<uint64_t> skyRouteFrame{0}, skyFlushFrame{0}, skyPassFrame{0};
bool sky_eye_log_on() {
    return skyLog.load(std::memory_order_relaxed) || skyFixAtLaunch.load(std::memory_order_relaxed) == 1 ||
           sky_own_rule_asked();
}
bool sky_eye_fix_on() {
    return skyFix.load(std::memory_order_relaxed);
}
bool sky_eye_rule_asked() {
    return skyFixAtLaunch.load(std::memory_order_relaxed) == 1 || sky_own_rule_asked();
}
bool sky_eye_remapping() {
    return skyRemapping.load(std::memory_order_relaxed);
}

namespace {

struct GridPipe {
    uint64_t hash = 0;
    dxil::RayGridShape shape;
    uint32_t threads[3] = {};
};
struct DrawPipe {
    std::pair<uint64_t, uint64_t> hash{};
    dxil::EyeUvShape uv;
    std::vector<dxil::EyeUvSource> sources;  // each sample at the eye's UV: its texture's register or index row
    std::string untied;                      // why a sample's texture can't be told (the fix refused there)
};
// A scene pipeline reading by the view's own pixel at (SV_Position - c.xy) / c.zw (haze and fog maps): the log's.
struct FogPipe {
    std::pair<uint64_t, uint64_t> hash{};
    dxil::ScreenUvShape shape;
};
SRWLOCK skyLock = SRWLOCK_INIT;
std::unordered_map<const void*, std::shared_ptr<const GridPipe>> grids;
std::unordered_map<const void*, std::shared_ptr<const DrawPipe>> draws;
std::unordered_map<const void*, std::shared_ptr<const FogPipe>> fogs;
// The textures made from the grid's map, by hops: 0 its writer's outputs (never let go but all at once), 1 the outputs
// of a dispatch reading one of those (the game's upscaling), 2 of one reading a hop-1 texture (its second pass). The
// sky's samples at the eye's UV are tied to them; nothing past two hops (a lighting pass reading the sky's map isn't
// the map). All of it starts again when the grid's writer is another pipeline.
// Each texture is kept while it was seen in the last kChainAge frame counts (a game's sets in flight), at most kChainMost
// in a hop (the oldest goes then, said once).
std::mutex derivedLock;
struct HopEntry {
    ID3D12Resource* r = nullptr;
    uint64_t frame = 0;  // (the frame count it was last an output in)
    // (the log's) where it came from: the grid writer's dispatches it was made from (a bit each: its place in the frame
    // count), the dispatch that wrote it (its shader, groups) and its size and format as its UAV names it
    uint32_t from = 0;
    uint64_t cs = 0;
    uint32_t groups[2] = {}, w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint8_t dim = 0;
    const void* pso = nullptr;  // (the own map) the pipeline of the dispatch that wrote it
};
// (the own map) the chain's textures past the grid's outputs whose transitions are followed: each its last state as
// recorded (kStateUnknown: none seen since it was watched). Lock-free: the barrier hook only compares pointers.
constexpr int kWatch = 16;
constexpr uint32_t kStateUnknown = 0xFFFFFFFFu;
struct Watch {
    std::atomic<ID3D12Resource*> r{nullptr};
    std::atomic<uint32_t> state{kStateUnknown};
    // (the state log) its last transition (list, type, state before, frame count), its last UAV write by a dispatch
    // (list, type, frame count), the barrier kinds seen on it (1 legacy, 2 enhanced)
    std::atomic<List*> tList{nullptr}, wList{nullptr};
    std::atomic<uint8_t> tType{0xFF}, wType{0xFF}, kinds{0};
    std::atomic<uint32_t> tBefore{kStateUnknown};
    std::atomic<uint64_t> tFrame{0}, wFrame{0};
    std::atomic<uint64_t> tGen{0};  // (its last transition's list's recording: a list reset is another recording)
};
Watch watch[kWatch];
std::atomic<uint32_t> watchNext{0};
std::atomic<bool> watchOn{false};
void watch_add(ID3D12Resource* r) {
    for (Watch& w : watch)
        if (w.r.load(std::memory_order_relaxed) == r) return;
    Watch& w = watch[watchNext.fetch_add(1, std::memory_order_relaxed) % kWatch];
    w.r.store(nullptr, std::memory_order_relaxed);
    w.state.store(kStateUnknown, std::memory_order_relaxed);
    w.tList.store(nullptr), w.wList.store(nullptr), w.tType.store(0xFF), w.wType.store(0xFF), w.kinds.store(0);
    w.tBefore.store(kStateUnknown), w.tFrame.store(0), w.wFrame.store(0), w.tGen.store(0);
    w.r.store(r, std::memory_order_release);
    watchOn.store(true, std::memory_order_relaxed);
}
void watch_forget(ID3D12Resource* r) {
    for (Watch& w : watch)
        if (w.r.load(std::memory_order_relaxed) == r) w.r.store(nullptr, std::memory_order_relaxed);
}
// (the own map) each UAV-capable resource's stamp as made (view_age_tick), while the own map was asked at launch: a
// heap slot's view of its address written before that is an earlier resource's (an address given again)
SRWLOCK madeLock = SRWLOCK_INIT;
std::unordered_map<const void*, uint32_t> madeAge;
std::atomic<bool> madeAny{false};
constexpr size_t kMadeMost = 65536;
uint32_t made_age(const void* r) {
    if (!madeAny.load(std::memory_order_relaxed)) return 0;
    AcquireSRWLockShared(&madeLock);
    const auto it = madeAge.find(r);
    const uint32_t a = it != madeAge.end() ? it->second : 0;
    ReleaseSRWLockShared(&madeLock);
    return a;
}
// (the own map) the pipelines that write the right eye's versions in force: their dispatches still refresh what they
// write while the chain's walk is closed (a pointer compare a dispatch).
std::atomic<const void*> ownMakers[4] = {};
// (... and every pipeline that made a paired right version this session: a pair let go is found again while the walk
// is closed)
std::atomic<const void*> ownMakersKept[4] = {};
std::atomic<uint32_t> ownMakersKeptN{0};
bool old_way(int bit);
bool own_maker(const void* pso) {
    for (const auto& m : ownMakers)
        if (pso && m.load(std::memory_order_relaxed) == pso) return true;
    for (const auto& m : ownMakersKept)
        if (pso && !old_way(262144) && m.load(std::memory_order_relaxed) == pso) return true;
    return false;
}
void own_maker_keep(const void* pso) {
    if (!pso || own_maker(pso)) return;
    ownMakersKept[ownMakersKeptN.fetch_add(1, std::memory_order_relaxed) % 4].store(pso, std::memory_order_relaxed);
}
struct DerivedFrom {
    const void* pso = nullptr;
    uint32_t from = 0;
    uint64_t cs = 0;
    uint32_t groups[2] = {};
    const std::vector<DescRecord>* recs = nullptr;
};
std::vector<HopEntry> hops[3];
constexpr uint64_t kChainAge = 4;
constexpr size_t kChainMost = 64;
// (the log's) textures that left the chain lately, and the last compute dispatch that wrote each texture seen
struct Dropped {
    ID3D12Resource* r = nullptr;
    int hop = 0;
    uint64_t frame = 0;
    bool byCap = false;
};
Dropped chainDropped[64];
uint32_t droppedNext = 0, droppedAge = 0, droppedCap = 0;  // (counts since the last grids line)
bool capSaid = false;
uint64_t chainNow = 0, prunedAt = 0;  // (the chain's latest frame count, and the last it was pruned in)
struct Writer {
    uint64_t cs = 0, frame = 0;
    uint32_t groups[2] = {};
    int index = -1;  // (its dispatch's place among the grid writer's in its count; -1 another shader)
};
std::unordered_map<ID3D12Resource*, Writer> writers;
std::atomic<const void*> hopsWriter{nullptr};
// (one more each time hopsWriter changes: the sky's change check starts again)
std::atomic<uint64_t> writerGen{0};
std::atomic<uint32_t> hopsGen{0};  // (one more each time a texture joins or leaves the chain: untied ones judged again)
// The pipelines whose twins carry the sky rule (they remap whenever the rows do): each must stand tied.
std::unordered_map<const void*, int> ruled;
constexpr size_t kHopMost[3] = {8, 16, 16};  // (the tests' control: the chain by count, as before)
// The per-dispatch walk runs only while a sky pipeline has no verdict yet (the chain is then still being learned).
std::atomic<bool> chainOpen{true};
// (the tests' controls: false judges a slot whatever pipeline its address names now, as before the reading check;
// `oldVerdicts` true: one read off the map unties for good and an unmeasured pipeline blocks nothing, as before)
std::atomic<bool> readingCheck{true}, oldVerdicts{false};
// (the tests' controls: 1 the chain by count; 2 the first grid of rays measured, not the one the sky reads; 4 no check
// of the sky reading another grid frame to frame; 8 the missing-stamp line by time; 16 the first sky pipeline alone
// names the grid (an order flip starting the change check again); 32 no hold while its textures aren't told; 64 a
// change told by the dispatch's place; 128 the textures read not kept fresh in the chain; 256 grids told apart by their
// edges in the eyes now (a head's turn between counts a change); 512 pipelines compared with a first one not told;
// 1024 the change check kept across a grid writer made again at its old address; 2048 the made-again line only when
// no read came between; 8192 the walk closed once every sky pipeline is tied, the own map asked or not; the own map's
// guards: 16384 the first view record of a texture taken (no stamps), 32768 a pair kept through a release until the
// next rows, 65536 its state checked only when paired, 131072 the pairs used though one sample has none, 262144 the
// makers of let-go pairs not kept; 524288 a slot copied while pairs were let go left as written; 1048576 the heap scan
// before the state check; 2097152 aliasing barriers not followed; 4194304 the right version's list the left's only;
// 8388608 any submission order taken; 33554432 any recording of the list taken; 67108864 placed pairs again after
// two aliasing drops)
std::atomic<int> oldWays{0};
std::atomic<uint64_t> missFrom{0}, missTo{0};  // (the tests: slots of these frame counts read as not told)
std::atomic<uint64_t> differReads{0};          // (the tests: reads whose sky pipelines named different grids)
bool old_way(int bit) {
    return (oldWays.load(std::memory_order_relaxed) & bit) != 0;
}

template <class T>
std::shared_ptr<const T> find_in(const std::unordered_map<const void*, std::shared_ptr<const T>>& m, const void* p) {
    AcquireSRWLockShared(&skyLock);
    std::shared_ptr<const T> found;
    if (const auto it = m.find(p); it != m.end()) found = it->second;
    ReleaseSRWLockShared(&skyLock);
    return found;
}

// Our copy: up to 16 rows of the root CBV at b0 by their indices, then a stamp, at a byte offset of our buffer.
constexpr char kSkyCopyCs[] = R"(
cbuffer G : register(b0) { float4 rows[4096]; };
cbuffer I : register(b1) { uint4 idx[4]; uint4 info; };
RWByteAddressBuffer o : register(u0);
[numthreads(16, 1, 1)] void main(uint i : SV_GroupThreadID) {
    if (i < info.y) o.Store4(info.x + i * 16, asuint(rows[idx[i >> 2][i & 3]]));
    if (i == 15) o.Store4(info.x + info.y * 16, uint4(info.z, info.w, 0x45594b53u, 0));
}
)";
constexpr uint32_t kSkyConstants = 20;  // idx[4], info
constexpr uint32_t kSkySlots = 8, kSkySlotBytes = 1024, kSkyLag = 3;
// Up to kGridCopies dispatches of a grid's writer a frame count copied (a shader may also draw other maps: a
// paraboloid by a switch row), each its 3 rows and its switch row, then a stamp.
constexpr uint32_t kGridCopies = 3, kGridRows = 4, kGridCopyBytes = (kGridRows + 1) * 16;
// The eyes' 14 rows (the first sky pipeline drawn); then for each sky pipeline drawn that frame count (up to kPipes)
// the rows its samples take their texture's index from; the haze rows last. Each copy ends in its stamp.
constexpr uint32_t kEyeAt = 256, kEyeRows = 14, kIndexRows = 2, kPipes = 4, kPipeAt = 512,
                   kPipeBytes = (kIndexRows + 1) * 16, kFogAt = 768, kFogRows = 2;
static_assert(kGridCopies * kGridCopyBytes <= kEyeAt && kEyeAt + (kEyeRows + 1) * 16 <= kPipeAt &&
                  kPipeAt + kPipes * kPipeBytes <= kFogAt && kFogAt + (kFogRows + kIndexRows + 1) * 16 <= kSkySlotBytes,
              "a slot");
// A sky pipeline's verdict stands once kConfirmReads reads in a row found every sample on the grid's map; a pipeline
// not drawn for kActiveFrames counts no more.
// The same number of reads in a row off it unties; a read that can't tell (a descriptor not followed) is none.
constexpr int kConfirmReads = 8;
constexpr uint64_t kActiveFrames = 120;
// An untied pipeline judged again after this long, or once the chain's textures change; a tied one losing its map
// keeps the last rows up to kHoldFrames while it is judged anew.
constexpr uint64_t kRejudgeMs = 5000, kHoldFrames = 60;
// Seconds of sky draws copied without one read back (their stamp missing) before the line says so.
constexpr uint64_t kNoReadMs = 3000, kNoReadFrames = 90;
constexpr int kSources = 4;  // the samples at the eye's UV a sky pipeline is tied by
constexpr uint32_t kStampMagic = 0x45594b53u;
// Frames in a row with a sky drawn and no grid read before the line says so (the grid assumed the left eye's).
constexpr uint32_t kNoGridFrames = 60;

constexpr int kCopyOutputs = 6;
struct GridCopy {
    uint32_t w = 0, h = 0, groups[2] = {};  // (w, h 0: its map not in a table we follow)
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    // Its outputs (its table's UAVs as recorded at its dispatch): the sky's samples name the grid they read by these.
    ID3D12Resource* out[kCopyOutputs] = {};
    uint32_t outW[kCopyOutputs] = {}, outH[kCopyOutputs] = {};
    DXGI_FORMAT outFormat[kCopyOutputs] = {};
    uint8_t outDim[kCopyOutputs] = {};
    int outN = 0;
};
// A sky sample's texture as the draw bound it: a fixed register's resource, or a bindless table's base and the row of
// the copy its index is in.
struct SourceAt {
    bool bindless = false;
    ID3D12Resource* fixed = nullptr;
    UINT64 table = 0;
    uint32_t rangeSpace = 0, rangeLower = 0;
    std::shared_ptr<const RootShape> shape;
    int param = -1, rowAt = -1, comp = 0;
};
// A sky pipeline drawn in a frame count: its samples' textures as its draw bound them.
struct PipeAt {
    const void* pso = nullptr;
    // (its reading: a pipeline made again at a released one's address is another reading, so a slot of the old one
    // read late never judges the new one)
    std::shared_ptr<const DrawPipe> pipe;
    std::pair<uint64_t, uint64_t> hash{};
    SourceAt src[kSources];
    int sources = 0;
    std::string untied;   // (why its samples can never be told by their shape: no verdict but "untied")
    std::string miss;     // (why they couldn't be told at this draw: no verdict at all)
    bool copied = false;  // (its index rows copied: read once the stamp is there, after its `indexRows` rows)
    uint32_t indexRows = 0;
};
struct Slot {
    uint64_t gridFrame = 0, eyeFrame = 0;  // the frame (+1) each copy was recorded for; 0: none
    PipeAt pipes[kPipes];
    int pipeN = 0;
    uint64_t fogFrame = 0;
    std::pair<uint64_t, uint64_t> fogHash{};
    dxil::ScreenUvShape fog;
    // (the own map) the chain's watched textures and their states as recorded when the first sky pipeline drew
    ID3D12Resource* watchR[16] = {};
    uint32_t watchS[16] = {};
    // (the state log) the same textures' last transition and write as recorded at the sky's draw, its list, and how
    // the draw went (SkyRoute, 0xFF: not told; a grouped one's flush, 0xFF: none seen)
    struct WatchAt {
        List *tList = nullptr, *wList = nullptr;
        uint8_t tType = 0xFF, wType = 0xFF, kinds = 0;
        uint32_t tBefore = 0;
        uint64_t tFrame = 0, wFrame = 0;
    };
    WatchAt watchAt[16];
    List* skyList = nullptr;
    uint8_t skyType = 0xFF, route = 0xFF, keep = 0, flushWhy = 0xFF;
    bool byTwin = false;
    // (the log's) the haze's samples' textures as its draw bound them (index rows copied after its two rows)
    SourceAt fogSrc[kSources];
    int fogSources = 0;
    uint32_t fogRowsN = kFogRows;
    float eyeX[2] = {}, eyeW = 0;
    uint32_t threads[2] = {};
    uint64_t cs = 0;
    std::pair<uint64_t, uint64_t> draw{};
    dxil::RayGridShape grid;
    dxil::EyeUvShape uv;
    GridCopy copies[kGridCopies];
    uint32_t gridDispatches = 0, gridCopied = 0;  // ... in that frame count, so far
    // (as measured) the copy taken, and how many of them were rays (the switch row says)
    uint32_t w = 0, h = 0, groups[2] = {}, rayGrids = 0;
};
// What a grid is, which a head's turn can't alter: its rows' lengths and the angles between them; and where it points
// against the eyes of its own frame count (for two grids of one shape).
struct GridId {
    bool ok = false, edgesOk = false;
    double shape[6] = {}, edges[4] = {};
};
struct Cap {
    std::mutex setupLock;
    ID3D12Device* device = nullptr;
    bool tried = false;
    std::atomic<bool> ready{false};
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> buffer, readback;
    const uint8_t* mapped = nullptr;
    std::mutex lock;  // what follows
    Slot slot[kSkySlots];
    uint64_t eyeOf[kSkySlots] = {};  // (slots_in_frame_order's view: the eye copies' frames)
    uint64_t fogOf[kSkySlots] = {};  // (... the haze copies')
    uint32_t noGrid = 0;
    float h[2][8] = {};  // the rows the twins read (sky_eye_rows): each eye's remap, [0] 0 the game's read
    std::string rowsSaid, rowsPending;
    uint64_t rowsMs = 0;
    std::string fogSaid;
    uint64_t fogMs = 0;
    // (the log's chain, the sky's reads and the haze's samples: as last said, when)
    std::string chainSaid, readsSaid, hazeSaid;
    uint64_t chainMs = 0, readsMs = 0, hazeMs = 0;
    SkyLine line;   // the line's numbers over the last measurements, and as last said
    Slot gridSlot;  // the last grid measured (its dispatch's counts, sizes and rows)
    // Each sky pipeline's verdict (decided per pipeline, standing until the pipeline, the grid's writer or its map's
    // size changes): 0 none yet, 1 tied (every sample at the eye's UV on the grid's map), 2 untied.
    struct Verdict {
        int state = 0, good = 0, bad = 0;  // (reads in a row on the grid's map, and off it)
        bool structural = false;           // (untied by its shape: never judged again)
        int saidState = 0;                 // (the line's last: 1 tied, 2 untied with saidWhy, 0 judged anew)
        std::string saidWhy;
        ID3D12Resource* tex[kSources] = {};
        std::string why;
        std::pair<uint64_t, uint64_t> hash{};
        uint64_t lastFrame = 0, heldFrom = 0;  // (heldFrom: the frame a tied one lost its map, the rows held from)
        uint64_t untiedMs = 0;
        uint32_t gen = 0;            // (the chain's generation when untied)
        const void* pipe = nullptr;  // (the reading it is of)
    };
    std::unordered_map<const void*, Verdict> verdicts;
    // Pipelines carrying the rule that were drawn but not measured: the frame and why (said once per reason).
    struct Unmeasured {
        uint64_t lastFrame = 0;
        std::string said;
    };
    std::unordered_map<const void*, Unmeasured> unmeasured;
    const void* verdictWriter = nullptr;
    uint32_t verdictW = 0, verdictH = 0;
    uint64_t readMs = 0, copiedMs = 0;        // (the last read back and the last sky copy: the missing-stamp line)
    uint64_t readFrame = 0, copiedFrame = 0;  // (... in frame counts: a stall of the game's frames isn't a miss)
    bool noReadSaid = false;
    // The grid copy whose map the sky read last, and reads still refused after it changed (another grid each frame).
    // The grid the sky read last (by its edges: what it is, not its dispatch's place), its recent changes, a change's
    // hold (the last rows a few reads), going back and forth (the game's sky until it settles), when each was said.
    int lastChosen = -1, changeHold = 0;
    bool haveLast = false, alternating = false;
    double lastEdges[4] = {};
    GridId lastId;
    std::vector<uint64_t> changeMs;
    uint64_t changeSayMs = 0, differSayMs = 0;
    bool differSaid = false;
    uint32_t noTell = 0;     // (reads in a row whose first sky pipeline's textures weren't told: the last rows held)
    uint64_t openSince = 0;  // (the frame count the chain's walk opened: backs off after a while)
    const void* chosenWriter = nullptr;  // (lastChosen's grid writer: another, nothing changed)
    uint64_t chosenWriterGen = 0;        // (... and its generation: a writer made again at the address is another)
    const void* lastWriterSeen = nullptr;  // (the last writer a read had, and its generation: the line's)
    uint64_t lastWriterSeenGen = 0;
    std::pair<uint64_t, uint64_t> chosenDraw{};
    std::string gridsKey;  // (the log's grids line: its key as last said, how often, when)
    int gridsSaid = 0;
    uint64_t gridsMs = 0;
    // The sky's own map: the game's index of the left eye's version and the right eye's version's, each texture, the
    // sky's range they were found in, the frame count of the read that found or last saw it; why none (said once per
    // reason), and the line for a pair found or let go.
    struct OwnPair {
        uint32_t left = 0, right = 0;
        ID3D12Resource *lt = nullptr, *rt = nullptr;
        SourceAt range;
        uint64_t frame = 0;
    };
    OwnPair own[4];
    int ownN = 0;
    bool ownComplete = false;  // (the last read had a pair for every sample: the rows hold them, else none)
    std::string ownWhySaid, ownSay;
    uint64_t ownWhyMs = 0;
    bool bothSaid = false;
    std::string stateKey;  // (the state log: its answers as last said, when)
    uint64_t stateMs = 0;
};
Cap cap;

// Our objects are the session device's: another device (a new session) or the session's end lets them go, with
// the pipelines found (their addresses are the old device's).
void drop_objects() {
    cap.ready.store(false, std::memory_order_release);
    if (cap.readback && cap.mapped) cap.readback->Unmap(0, nullptr);
    cap.mapped = nullptr;
    if (cap.buffer) bury(std::move(cap.buffer));
    if (cap.readback) bury(std::move(cap.readback));
    cap.root.Reset(), cap.pso.Reset();
    cap.tried = false;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        for (Slot& s : cap.slot) s = Slot{};
        std::fill(std::begin(cap.eyeOf), std::end(cap.eyeOf), 0);
        std::fill(std::begin(cap.fogOf), std::end(cap.fogOf), 0);
        for (auto& row : cap.h) std::fill(std::begin(row), std::end(row), 0.0f);  // (no old session's remap)
        cap.rowsSaid.clear(), cap.rowsPending.clear(), cap.fogSaid.clear();
        cap.noGrid = 0;
        cap.line = SkyLine{};
        cap.gridSlot = Slot{};
        cap.verdicts.clear();
        cap.unmeasured.clear();
        cap.readMs = cap.copiedMs = 0;
        cap.readFrame = cap.copiedFrame = 0;
        cap.noReadSaid = false;
        cap.lastChosen = -1, cap.changeHold = 0, cap.haveLast = cap.alternating = cap.differSaid = false;
        cap.changeMs.clear(), cap.changeSayMs = cap.differSayMs = 0, cap.noTell = 0, cap.openSince = 0;
        cap.gridsKey.clear(), cap.gridsSaid = 0, cap.gridsMs = 0;
        cap.ownN = 0, cap.ownWhySaid.clear(), cap.ownWhyMs = 0, cap.stateKey.clear(), cap.stateMs = 0;
        cap.ownComplete = false;
        for (auto& m : ownMakers) m.store(nullptr, std::memory_order_relaxed);
        for (auto& m : ownMakersKept) m.store(nullptr, std::memory_order_relaxed);
    }
    skyRemapping.store(false, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(derivedLock);
    for (auto& v : hops) v.clear();
    writers.clear();
    hopsWriter.store(nullptr);
    writerGen.fetch_add(1);
    hopsGen.fetch_add(1);
    skyDerivedN.store(0, std::memory_order_relaxed);
    chainOpen.store(true, std::memory_order_relaxed);
}

// Only the owner queue ever touches the aliased grid. There are no private queue dependencies.
struct FogFlow {
    std::mutex submit;
    ComPtr<ID3D12CommandQueue> owner;
    std::atomic<bool> stopped{false}, ready{false};
    const void* writer = nullptr;
    ID3D12CommandQueue* writerQueue = nullptr;
    uint64_t writerGeneration = 0, writerFrame = 0;
    UINT writerIndex = 0;
};
FogFlow flow;

bool cap_setup() {
    if (cap.ready.load(std::memory_order_acquire) && cap.device == device.Get()) return true;
    std::lock_guard<std::mutex> lock(cap.setupLock);
    if (cap.device != device.Get()) {  // (a new session's device: everything made again)
        drop_objects();
        cap.device = device.Get();
    }
    if (cap.tried) return cap.ready.load();
    cap.tried = true;
    if (!device) return false;
    Own own;
    ComPtr<ID3DBlob> code, errors, blob;
    D3D12_ROOT_PARAMETER p[3] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {1, 0, kSkyConstants};
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                           0,
                           uint64_t(kSkySlots) * kSkySlotBytes,
                           1,
                           1,
                           1,
                           DXGI_FORMAT_UNKNOWN,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    void* m = nullptr;
    bool ok = SUCCEEDED(D3DCompile(kSkyCopyCs, sizeof(kSkyCopyCs) - 1, "mv12_sky", nullptr, nullptr, "main", "cs_5_0",
                                   0, 0, &code, &errors)) &&
              SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
              SUCCEEDED(rootOriginal(device.Get(), 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&cap.root)));
    if (ok) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = cap.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        ok = SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&cap.pso))) &&
             SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&cap.buffer)));
    }
    if (ok) {
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        ok = SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                       nullptr, IID_PPV_ARGS(&cap.readback))) &&
             SUCCEEDED(cap.readback->Map(0, nullptr, &m));
    }
    if (!ok) {
        log_line("d3d12 multiview: sky eye: our rows' copy not made (shader, root signature or buffers): not measured");
        return false;
    }
    cap.mapped = static_cast<const uint8_t*>(m);
    cap.ready.store(true, std::memory_order_release);
    return true;
}

// A reason the rows weren't read, said once each (a few kinds).
void not_read(const char* what, const char* why) {
    static std::mutex lock;
    static std::vector<std::string> seen;
    std::lock_guard<std::mutex> l(lock);
    const std::string key = std::string(what) + why;
    for (const std::string& s : seen)
        if (s == key) return;
    if (seen.size() >= 16) return;
    seen.push_back(key);
    logf("d3d12 multiview: sky eye: %s not read here: %s", what, why);
}

// Where list `l` can take our dispatch and copy, and the root CBV of (space, reg) the reading stage sees (compute: all
// of them; the sky: one visible to the vertex shader) bound now; 0: none (`why` set), or its buffer known to end
// before the last row read.
D3D12_GPU_VIRTUAL_ADDRESS root_cbv(List* l, const ListState& s, bool compute, uint32_t space, uint32_t reg,
                                   const int* rows, uint32_t n, const char*& why,
                                   uint8_t stage = D3D12_SHADER_VISIBILITY_VERTEX, uint8_t* visibility = nullptr) {
    why = nullptr;
    if (s.renderPass) return why = "inside a render pass", 0;
    const D3D12_COMMAND_LIST_TYPE t = l->GetType();
    if (t != D3D12_COMMAND_LIST_TYPE_DIRECT && t != D3D12_COMMAND_LIST_TYPE_COMPUTE)
        return why = "on a list that takes no dispatch", 0;
    const std::shared_ptr<const RootShape> shape = shape_of(compute ? s.computeRoot : s.gfxRoot);
    if (!shape) return why = "its root signature wasn't read", 0;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& p = shape->params[i];
        if (!p.rootCbv || p.cbvReg != reg || p.cbvSpace != space) continue;
        if (!compute && p.visibility != D3D12_SHADER_VISIBILITY_ALL && p.visibility != stage)
            continue;  // (another stage's buffer at that register)
        if (visibility) *visibility = p.visibility;
        const D3D12_GPU_VIRTUAL_ADDRESS va = compute ? (s.computeKind[i] == 3 ? s.computeVa[i] : 0) : s.gfxCbv[i];
        if (!va) return why = "its constant buffer isn't bound yet", 0;
        int last = 0;
        for (uint32_t k = 0; k < n; ++k) last = std::max(last, rows[k]);
        D3D12_GPU_VIRTUAL_ADDRESS end = 0;  // (0: its size not known)
        AcquireSRWLockShared(&liveBufLock);
        if (auto it = liveBufs.upper_bound(va); it != liveBufs.begin() && (--it)->second.end > va) end = it->second.end;
        ReleaseSRWLockShared(&liveBufLock);
        if (end && va + (uint64_t(last) + 1) * 16 > end) return why = "its buffer ends before the last row read", 0;
        return va;
    }
    return why = "its constant buffer isn't a root CBV the stage sees (a table)", 0;
}

// Our copy of `n` rows of the buffer at `va` into the slot's bytes at `at`, stamped with frame `f`; the list's
// compute state (and the pipeline) put back.
void copy_rows(List* l, ListState& s, D3D12_GPU_VIRTUAL_ADDRESS va, const int* rows, uint32_t n, uint32_t slot,
               uint32_t at, uint64_t f, ID3D12Resource* buffer = nullptr, ID3D12Resource* readback = nullptr) {
    const bool privateSample = buffer != nullptr;
    if (!privateSample) {
        buffer = cap.buffer.Get();
        readback = cap.readback.Get();
    }
    uint32_t k[kSkyConstants] = {};
    for (uint32_t i = 0; i < n && i < 16; ++i) k[i] = static_cast<uint32_t>(rows[i] >= 0 ? rows[i] : 0);
    k[16] = slot * kSkySlotBytes + at, k[17] = n, k[18] = static_cast<uint32_t>(f),
    k[19] = static_cast<uint32_t>(f >> 32);
    if (s.grp.draws) group_flush(l, s, kGrpOurs);
    Own own;
    l->SetPipelineState(cap.pso.Get());
    l->SetComputeRootSignature(cap.root.Get());
    l->SetComputeRootConstantBufferView(0, va);
    l->SetComputeRoot32BitConstants(1, kSkyConstants, k, 0);
    l->SetComputeRootUnorderedAccessView(2, buffer->GetGPUVirtualAddress());
    l->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {buffer, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    const uint64_t offset = privateSample ? at : uint64_t(slot) * kSkySlotBytes;
    l->CopyBufferRegion(readback, offset, buffer, offset, privateSample ? (n + 1) * 16 : kSkySlotBytes);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    l->ResourceBarrier(1, &b);
    restore_compute(l, s);
    s.boundTwin = nullptr;  // (restore_compute bound the game's pipeline)
    skyCopies.fetch_add(1, std::memory_order_relaxed);
}

bool stamped(const uint8_t* p, uint64_t f) {
    uint32_t st[4];
    std::memcpy(st, p, sizeof(st));
    return (uint64_t(st[1]) << 32 | st[0]) == f && st[2] == kStampMagic;
}

}  // namespace

// The UAV and SRV records of a list's compute tables now (from the descriptors we follow).
void table_records(const ListState& s, std::vector<DescRecord>& uavs, std::vector<DescRecord>& srvs) {
    const std::shared_ptr<const RootShape> shape = s.computeRoot ? shape_of(s.computeRoot) : nullptr;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!shape || !step) return;
    for (size_t i = 0; i < shape->params.size() && i < 64; ++i) {
        const TableShape& t = shape->params[i];
        if (!t.table || t.sampler || !s.computeTables[i]) continue;
        for (uint32_t k = 0; k < t.count && k < 64; ++k) {
            if (!(t.used >> k & 1)) continue;
            DescRecord d;
            if (!census_descriptor(s.computeTables[i] + static_cast<UINT64>(k) * step, d) || !d.resource) continue;
            if (d.kind == 2) uavs.push_back(d);
            if (d.kind == 1) srvs.push_back(d);
        }
    }
}
void table_resources(const ListState& s, std::vector<ID3D12Resource*>& uavs, std::vector<ID3D12Resource*>& srvs) {
    std::vector<DescRecord> u, v;
    table_records(s, u, v);
    for (const DescRecord& d : u) uavs.push_back(d.resource);
    for (const DescRecord& d : v) srvs.push_back(d.resource);
}
int hop_locked(ID3D12Resource* r) {
    for (int h = 0; h < 3 && r; ++h)
        for (const HopEntry& e : hops[h])
            if (e.r == r) return h;
    return -1;
}
// The hop of a texture (-1: not made from the grid's map).
int hop_of(ID3D12Resource* r) {
    std::lock_guard<std::mutex> lock(derivedLock);
    return hop_locked(r);
}
// (the log's) a texture's entry in the chain; false: not made from the grid's maps
bool hop_entry(ID3D12Resource* r, HopEntry& out, int& hop) {
    std::lock_guard<std::mutex> lock(derivedLock);
    for (int h = 0; h < 3 && r; ++h)
        for (const HopEntry& e : hops[h])
            if (e.r == r) return out = e, hop = h, true;
    return false;
}
bool is_derived(ID3D12Resource* r) {
    return hop_of(r) >= 0;
}
void drop_locked(ID3D12Resource* r, int h, uint64_t f, bool byCap) {
    chainDropped[droppedNext++ % 64] = Dropped{r, h, f, byCap};
    ++(byCap ? droppedCap : droppedAge);
}
// Outputs at hop `h` in frame count `f`; from the grid's writer `writer` (hop 0): another writer starts it again.
void derive(const std::vector<ID3D12Resource*>& outputs, int h, const void* writer = nullptr, uint64_t f = 0,
            const DerivedFrom* origin = nullptr) {
    if (!f) f = frames.load(std::memory_order_relaxed) + 1;
    const bool byCount = old_way(1);
    std::string capLine;
    {
        std::lock_guard<std::mutex> lock(derivedLock);
        if (writer && writer != hopsWriter.load()) {
            for (auto& v : hops) v.clear();
            hopsWriter.store(writer);
            writerGen.fetch_add(1);
            hopsGen.fetch_add(1);
            chainOpen.store(true, std::memory_order_relaxed);
        }
        chainNow = std::max(chainNow, f);
        const bool prune = !byCount && f != prunedAt;  // (once a frame count)
        if (prune) prunedAt = f;
        if (prune)
            for (int k = 0; k < 3; ++k) {  // (seen last more than kChainAge counts ago: gone)
                auto& v = hops[k];
                for (size_t i = 0; i < v.size();)
                    if (v[i].frame + kChainAge < f)
                        drop_locked(v[i].r, k, f, false), v.erase(v.begin() + static_cast<ptrdiff_t>(i)),
                            hopsGen.fetch_add(1);
                    else
                        ++i;
            }
        for (ID3D12Resource* r : outputs) {
            if (!r) continue;
            HopEntry* known = nullptr;
            for (auto& v : hops)
                for (HopEntry& e : v) known = e.r == r ? &e : known;
            if (known) {
                known->frame = std::max(known->frame, f);
                if (origin) known->from |= origin->from;
                continue;
            }
            auto& v = hops[h];
            const size_t most = byCount ? kHopMost[h] : kChainMost;
            if (v.size() >= most) {  // (full: the oldest that isn't one of this dispatch's own outputs goes)
                auto old = v.end();
                for (auto it = v.begin(); it != v.end(); ++it)
                    if (std::find(outputs.begin(), outputs.end(), it->r) == outputs.end() &&
                        (old == v.end() || (!byCount && it->frame < old->frame)))
                        old = it;
                if (old == v.end()) continue;
                drop_locked(old->r, h, f, true);
                v.erase(old);
                if (!byCount && !capSaid) {
                    capSaid = true;
                    char t[200];
                    std::snprintf(t, sizeof(t),
                                  "d3d12 multiview: sky eye: the chain's hop %d hit its cap of %zu textures (the "
                                  "oldest dropped; more outputs in %llu frame counts than it keeps)",
                                  h, kChainMost, static_cast<unsigned long long>(kChainAge));
                    capLine = t;
                }
            }
            HopEntry e{r, f};
            if (origin) {
                e.from = origin->from, e.cs = origin->cs, e.groups[0] = origin->groups[0],
                e.groups[1] = origin->groups[1], e.pso = origin->pso;
                if (origin->recs)
                    for (const DescRecord& d : *origin->recs)
                        if (d.resource == r)
                            e.w = d.w, e.h = d.h, e.format = d.format, e.dim = static_cast<uint8_t>(d.dim);
            }
            v.push_back(e);
            if (h >= 1 && state_log_on()) watch_add(r);
            hopsGen.fetch_add(1);
        }
        size_t n = 0;
        for (const auto& v : hops) n += v.size();
        skyDerivedN.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
    }
    if (!capLine.empty()) log_line(capLine.c_str());
}
// Textures a tied pipeline read: seen now (a closed chain's walk doesn't see their passes, and must not lose them).
void touch(ID3D12Resource* const* tex, int n) {
    if (old_way(128)) return;
    std::lock_guard<std::mutex> lock(derivedLock);
    for (int t = 0; t < n; ++t)
        for (auto& v : hops)
            for (HopEntry& e : v)
                if (tex[t] && e.r == tex[t]) e.frame = std::max(e.frame, chainNow);
}
// (the log's) the last compute dispatch writing each of `uavs`
void note_writers(const std::vector<ID3D12Resource*>& uavs, uint64_t cs, UINT x, UINT y, int index, uint64_t f) {
    if (!skyLog.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(derivedLock);
    if (writers.size() > 1024) writers.clear();
    for (ID3D12Resource* r : uavs) writers[r] = Writer{cs, f, {x, y}, index};
}

void sky_pipeline_made(const void* pso) {
    if (!skyDrawsN.load(std::memory_order_relaxed) && !skyFogsN.load(std::memory_order_relaxed) &&
        !skyRuledN.load(std::memory_order_relaxed))
        return;
    AcquireSRWLockExclusive(&skyLock);  // (a pipeline made at a released one's address isn't it)
    if (draws.erase(pso)) skyDrawsN.store(static_cast<uint32_t>(draws.size()), std::memory_order_relaxed);
    if (fogs.erase(pso)) skyFogsN.store(static_cast<uint32_t>(fogs.size()), std::memory_order_relaxed);
    if (ruled.erase(pso)) skyRuledN.store(static_cast<uint32_t>(ruled.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
    std::lock_guard<std::mutex> lock(cap.lock);
    cap.verdicts.erase(pso);
    cap.unmeasured.erase(pso);
}

void sky_rule_twin(const void* pso) {
    AcquireSRWLockExclusive(&skyLock);
    ruled[pso] = 1;
    skyRuledN.store(static_cast<uint32_t>(ruled.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

namespace {
bool pairs_name(const void* resource);
void drop_pairs(const void* resource, const char* why, bool late = false, bool say = true);
// (the own map) the textures of the pairs in the rows (left, right each), lock-free: a release, a barrier or a draw
// compares
std::atomic<ID3D12Resource*> pairTex[10] = {};
// (the own map) the textures whose release is followed for it (its own set, apart from F1b's `live`)
SRWLOCK followLock = SRWLOCK_INIT;
std::unordered_set<const void*> followedSet;
std::unordered_set<const void*> placedSet;  // (followLock: made as placed, so they can be aliased)
std::atomic<uint64_t> aliasingSeen{0}, aliasingPlaced{0};
std::atomic<bool> aliasSaid{false};  // (the aliasing line once per episode: again after a new pair)
std::atomic<uint32_t> placedDrops{0};  // (aliasing drops of placed pairs: from two on, none paired again)
bool is_placed(const void* r) {
    AcquireSRWLockShared(&followLock);
    const bool yes = placedSet.count(r) != 0;
    ReleaseSRWLockShared(&followLock);
    return yes;
}
bool is_followed(const void* r) {
    AcquireSRWLockShared(&followLock);
    const bool yes = followedSet.count(r) != 0;
    ReleaseSRWLockShared(&followLock);
    return yes;
}
}  // namespace
void sky_note_barriers(List* l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    // (an aliasing barrier: only a placed texture can be aliased; one naming a placed paired texture, or none (any
    // placed one) while a pair is placed, lets the pairs go; committed pairs never; 2097152 any pair, as before)
    if (sky_own_rule_asked() && pairs_name(nullptr))
        for (UINT i = 0; i < n; ++i) {
            if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_ALIASING) continue;
            aliasingSeen.fetch_add(1, std::memory_order_relaxed);
            const void* x[2] = {b[i].Aliasing.pResourceBefore, b[i].Aliasing.pResourceAfter};
            const bool all = old_way(2097152), any = !x[0] || !x[1];
            const void* hit = nullptr;
            bool drop = false;
            for (const auto& pt : pairTex)
                if (const void* p = pt.load(std::memory_order_relaxed);
                    p && (any || p == x[0] || p == x[1]) && (all || is_placed(p)))
                    drop = true, hit = any ? nullptr : p;
            if (!drop) continue;
            aliasingPlaced.fetch_add(1, std::memory_order_relaxed);
            drop_pairs(hit, "named by an aliasing barrier", false, !aliasSaid.exchange(true));
            // (the second such drop: placed textures never paired again this session, so the sky can't flicker)
            if (placedDrops.fetch_add(1, std::memory_order_relaxed) + 1 == 2 && !old_way(67108864))
                log_line(
                    "d3d12 multiview: sky own map: placed textures no longer paired this session: the right eye "
                    "keeps the game's sky: its map shares memory with other textures");
            break;
        }
    if (!watchOn.load(std::memory_order_relaxed)) return;
    for (UINT i = 0; i < n; ++i) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
            (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY))  // (a split barrier's state is the end's)
            continue;
        for (Watch& w : watch)
            if (w.r.load(std::memory_order_relaxed) == b[i].Transition.pResource) {
                w.state.store(static_cast<uint32_t>(b[i].Transition.StateAfter), std::memory_order_relaxed);
                w.tBefore.store(static_cast<uint32_t>(b[i].Transition.StateBefore), std::memory_order_relaxed);
                w.tList.store(l, std::memory_order_relaxed);
                w.tType.store(l ? static_cast<uint8_t>(l->GetType()) : 0xFF, std::memory_order_relaxed);
                w.tFrame.store(frames.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                w.tGen.store(l ? state_of(l).recordGen : 0, std::memory_order_relaxed);
                w.kinds.fetch_or(1, std::memory_order_relaxed);
            }
    }
}
void sky_note_enhanced(UINT32 n, const D3D12_BARRIER_GROUP* groups) {
    if (!watchOn.load(std::memory_order_relaxed)) return;
    for (UINT32 g = 0; g < n; ++g)
        if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE)
            for (UINT32 i = 0; i < groups[g].NumBarriers; ++i)
                for (Watch& w : watch)
                    if (w.r.load(std::memory_order_relaxed) == groups[g].pTextureBarriers[i].pResource)
                        w.kinds.fetch_or(2, std::memory_order_relaxed);
}
namespace {
// (the state log) a dispatch's UAV writes of watched textures: its list
void watch_writes(List* l, const std::vector<DescRecord>& uavs) {
    if (!watchOn.load(std::memory_order_relaxed) || !state_log_on()) return;
    for (const DescRecord& d : uavs)
        for (Watch& w : watch)
            if (d.resource && w.r.load(std::memory_order_relaxed) == d.resource) {
                w.wList.store(l, std::memory_order_relaxed);
                w.wType.store(l ? static_cast<uint8_t>(l->GetType()) : 0xFF, std::memory_order_relaxed);
                w.wFrame.store(frames.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            }
}
}  // namespace

namespace {

// A sampled pair must link both injections to their scatter writes and to actual
// game reads. Retain identifiers and creation stamps, never live COM references.
struct FogPair {
    UINT width = 0, height = 0, output = 0;
    SourceAt range;
    fog_native::Candidate eye[2];
    uint64_t frame = 0;
};
static_assert(kFrames == 8);
constexpr UINT fogTail = 999900, fogBase = 606208, fogUBase = 475136;
FogPair learned;
FogPair fogSlots[kFrames];
fog_ticket::Slot proposed[kFrames];  // template only, never enables the shared constants
fog_ticket::Proof current_scatter();
bool fog_current(const FogPair& pair);

void fog_clear(int only = -1) {
    for (uint32_t i = 0; i < kFrames; ++i) {
        if (only >= 0 && i != static_cast<uint32_t>(only)) continue;
        // Clearing a proposal must never change upload bytes used by a submitted list.
        proposed[i] = {};
        fogSlots[i] = {};
    }
    if (only < 0) {
        learned = {};
        pairTex[8].store(nullptr);
        pairTex[9].store(nullptr);
    }
}

void pair_tex_mirror(bool use) {  // (cap's lock held)
    for (int i = 0; i < 4; ++i) {
        const bool have = use && i < cap.ownN;
        pairTex[2 * i].store(have ? cap.own[i].lt : nullptr, std::memory_order_relaxed);
        pairTex[2 * i + 1].store(have ? cap.own[i].rt : nullptr, std::memory_order_relaxed);
    }
}
// Rows 11 and 13 of every frame slot's constants back to no pair (0xffffffff), at once: lists recorded with them and
// not yet run read the game's index. Only while the rows hold the own map's pairs (else they are the stretch's).
void rows_unpaired(int only = -1) {
    fog_clear(only);
    if (!constantsMapped || !ownInRows.load(std::memory_order_relaxed)) return;
    const uint32_t none[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    for (uint32_t slot = 0; slot < kFrames; ++slot) {
        if (only >= 0 && slot != static_cast<uint32_t>(only)) continue;
        for (uint32_t v = 0; v < kViewsPerFrame; ++v) {
            uint8_t* at = constantsMapped + (slot * kViewsPerFrame + v) * kCbvBytes;
            std::memcpy(at + (dxil::kSkyRow + 1) * 16, none, 16);
            std::memcpy(at + (dxil::kSkyRow + 3) * 16, none, 16);
        }
    }
}
}  // namespace

namespace {
std::atomic<uint32_t> rowsGen{0};
// Pairs naming `resource` (null: all) let go at once: every frame slot's rows no pair, the line `why`.
std::atomic<bool> bumpLater{false};  // (the tests' control, 16777216: the count raised after the frame's check)
void drop_pairs(const void* resource, const char* why, bool late, bool say) {
    std::string gone;
    // (the count first: a frame copying its rows reads it after its copies, seq_cst against this, so it either sees
    // the clear below or this count; 16777216 the old order: cleared, then counted)
    const bool oldOrder = old_way(16777216);
    if (!oldOrder) rowsGen.fetch_add(1, std::memory_order_seq_cst);
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        for (int i = 0; i < cap.ownN;)
            if (!resource || cap.own[i].lt == resource || cap.own[i].rt == resource) {
                gone += (gone.empty() ? "" : ", ") + std::to_string(cap.own[i].left);
                cap.own[i] = cap.own[--cap.ownN];
                ownMakers[i].store(ownMakers[cap.ownN].load(std::memory_order_relaxed), std::memory_order_relaxed);
                ownMakers[cap.ownN].store(nullptr, std::memory_order_relaxed);
            } else {
                ++i;
            }
        cap.ownComplete = false;
        rows_unpaired();  // (every slot: the frames recorded and not yet run read the game's index)
        pair_tex_mirror(false);
        ownInRows.store(false, std::memory_order_relaxed);
        if (oldOrder && late)
            bumpLater.store(true, std::memory_order_relaxed);
        else if (oldOrder)
            rowsGen.fetch_add(1, std::memory_order_seq_cst);
    }
    if (say)
        logf(
            "d3d12 multiview: sky own map: let go at once: texture %p %s: index %s's pair; every frame slot's rows the "
            "game's index from now",
            resource, why, gone.empty() ? "no" : gone.c_str());
}
bool pairs_name(const void* resource) {
    for (const auto& x : pairTex)
        if (const void* p = x.load(std::memory_order_relaxed); p && (!resource || p == resource)) return true;
    return false;
}
}  // namespace

void sky_texture_gone(const void* resource) {
    if (madeAny.load(std::memory_order_relaxed)) {  // (its stamp and its following end with it: the cap never fills)
        AcquireSRWLockExclusive(&madeLock);
        madeAge.erase(resource);
        ReleaseSRWLockExclusive(&madeLock);
        AcquireSRWLockExclusive(&followLock);
        followedSet.erase(resource);
        placedSet.erase(resource);
        ReleaseSRWLockExclusive(&followLock);
    }
    if (!resource || !pairs_name(resource) || old_way(32768)) return;
    drop_pairs(resource, "released or made again");
}
void sky_note_placed(const void* resource) {
    if (!sky_own_rule_asked() || ownCalls || module_ending()) return;  // (as sky_note_created)
    AcquireSRWLockExclusive(&followLock);
    if (placedSet.size() < kMadeMost) placedSet.insert(resource);
    ReleaseSRWLockExclusive(&followLock);
}
uint32_t sky_rows_gen() {
    return rowsGen.load(std::memory_order_seq_cst);
}
void sky_rows_unpaired(uint32_t slot) {  // (frame.cpp: its rows copied with pairs let go meanwhile)
    if (old_way(524288)) return;         // (the tests' control: the dead pair left in the slot)
    std::lock_guard<std::mutex> lock(cap.lock);
    const bool was = ownInRows.exchange(true);  // (rows_unpaired writes only while the rows hold pairs)
    rows_unpaired(static_cast<int>(slot));
    ownInRows.store(was, std::memory_order_relaxed);
    log_line("d3d12 multiview: sky own map: a pair let go while the frame's rows were copied: that slot no pair");
}
std::atomic<int> rowsHookDrop{0};  // (the tests: pairs let go between the rows and their copies, this many frames)
void sky_rows_test_hook() {
    if (bumpLater.exchange(false)) rowsGen.fetch_add(1, std::memory_order_seq_cst);  // (the control's late count)
    if (rowsHookDrop.load(std::memory_order_relaxed) <= 0) return;
    rowsHookDrop.fetch_sub(1, std::memory_order_relaxed);
    if (pairs_name(nullptr)) drop_pairs(nullptr, "let go by the tests in the middle of the rows' copies", true);
}

void sky_note_created(const void* resource, D3D12_RESOURCE_FLAGS flags) {
    // (never our own work's, frame generation's included; never while the process ends: these tables may be gone)
    if (!sky_own_rule_asked() || !(flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || ownCalls || module_ending())
        return;
    AcquireSRWLockExclusive(&madeLock);
    const bool room = madeAge.size() < kMadeMost;
    if (room) madeAge[resource] = view_age_tick();
    madeAny.store(true, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&madeLock);
    // (its release followed from its making, while it surely lives: a pair is only ever of followed textures; never a
    // second sentinel, which would report a living texture released)
    if (room && !is_followed(resource) && keep_live(static_cast<ID3D12Resource*>(const_cast<void*>(resource)))) {
        AcquireSRWLockExclusive(&followLock);
        followedSet.insert(resource);
        ReleaseSRWLockExclusive(&followLock);
    }
}

void sky_texture_made(const void* resource) {
    sky_texture_gone(resource);  // (a resource made at a paired one's address: that one was released)
    if (madeAny.load(std::memory_order_relaxed)) {  // (its own stamp follows from note_created)
        AcquireSRWLockExclusive(&madeLock);
        madeAge.erase(resource);
        ReleaseSRWLockExclusive(&madeLock);
    }
    if (!skyDerivedN.load(std::memory_order_relaxed)) return;
    auto* const r = static_cast<ID3D12Resource*>(const_cast<void*>(resource));
    {
        std::lock_guard<std::mutex> lock(derivedLock);
        size_t n = 0;
        bool gone = false;
        for (auto& v : hops) {
            for (size_t i = 0; i < v.size(); ++i)
                if (v[i].r == r) v.erase(v.begin() + static_cast<ptrdiff_t>(i)), gone = true;
            n += v.size();
        }
        writers.erase(r);
        if (gone) hopsGen.fetch_add(1), skyDerivedN.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
    }
    watch_forget(r);
    std::lock_guard<std::mutex> lock(cap.lock);  // (a grid copy's outputs: no longer that texture)
    for (Slot& sl : cap.slot)
        for (GridCopy& c : sl.copies)
            for (int o = 0; o < c.outN; ++o)
                if (c.out[o] == r) c.out[o] = nullptr;
}

void sky_grid_forget(const void* pso) {
    // (the grid's writer let go: another made at its address starts it all again)
    if (pso && pso == hopsWriter.load()) {
        std::lock_guard<std::mutex> lock(derivedLock);
        if (pso == hopsWriter.load()) {
            for (auto& v : hops) v.clear();
            hopsWriter.store(nullptr);
            writerGen.fetch_add(1);
            hopsGen.fetch_add(1);
            chainOpen.store(true, std::memory_order_relaxed);
        }
    }
    if (!skyGridsN.load(std::memory_order_relaxed)) return;
    AcquireSRWLockExclusive(&skyLock);
    if (grids.erase(pso)) skyGridsN.store(static_cast<uint32_t>(grids.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

void sky_grid_check(const void* pso, uint64_t hash, const std::vector<uint8_t>& code,
                    const std::function<const std::string&()>& ir) {
    static std::mutex seenLock;
    static std::unordered_map<uint64_t, std::shared_ptr<const GridPipe>> seen;  // (by shader: one reading each)
    std::shared_ptr<const GridPipe> p;
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(seenLock);
        if (const auto it = seen.find(hash); it != seen.end()) p = it->second, known = true;
    }
    if (!known) {
        const std::string& text = ir();
        dxil::RayGridShape shape;
        if (text.find("@dx.op.threadId.i32") != std::string::npos && text.find("@dx.op.dot3.f32") != std::string::npos)
            shape = dxil::ray_grid_shape(text);
        if (shape.found) {
            auto made = std::make_shared<GridPipe>();
            made->hash = hash;
            made->shape = shape;
            psv_numthreads(code.data(), code.size(), made->threads);
            p = made;
            logf(
                "d3d12 multiview: sky eye: compute shader %016llx (%ux%ux%u threads) writes a grid of view rays by "
                "structure (origin + id.x dx + id.y dy, normalized: cb space%u b%u rows %d, %d, %d)",
                static_cast<unsigned long long>(hash), made->threads[0], made->threads[1], made->threads[2],
                shape.cbSpace, shape.cbReg, shape.originRow, shape.dxRow, shape.dyRow);
        }
        std::lock_guard<std::mutex> lock(seenLock);
        seen[hash] = p;
    }
    if (!p) return;
    const WorkGuard current(pso);  // (still the pipeline the work was queued for)
    if (!current.ok) return;
    AcquireSRWLockExclusive(&skyLock);
    grids[pso] = p;
    skyGridsN.store(static_cast<uint32_t>(grids.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

// (the log's haze: a scene pipeline's screen lookups by the view's own pixel)
void fog_check(ID3D12PipelineState* pso, const std::string& psIr) {
    dxil::ScreenUvShape f = dxil::screen_uv_shape(psIr);
    const WorkGuard current(pso);
    if (!current.ok) return;
    AcquireSRWLockExclusive(&skyLock);
    fogs.erase(pso);
    if (f.found && f.samples) {
        auto p = std::make_shared<FogPipe>();
        p->hash = pso_hashes(pso);
        p->shape = std::move(f);
        fogs[pso] = std::move(p);
    }
    skyFogsN.store(static_cast<uint32_t>(fogs.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

void sky_draw_check(ID3D12PipelineState* pso, const std::shared_ptr<Twin>& twin, const std::vector<uint8_t>& vs,
                    const std::vector<uint8_t>& ps) {
    AcquireSRWLockExclusive(&skyLock);  // (a pipeline made again at an old address isn't the old one)
    if (draws.erase(pso)) skyDrawsN.store(static_cast<uint32_t>(draws.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
    if (vs.empty() || ps.empty()) return;
    const std::string vsIr = dxil::disassemble(vs.data(), vs.size());
    if (vsIr.empty()) return;
    dxil::EyeUvShape uv = dxil::eye_uv_shape(vsIr);
    if (!uv.found) {
        if (skyLog.load(std::memory_order_relaxed)) {
            const std::string psIr = dxil::disassemble(ps.data(), ps.size());
            if (!psIr.empty()) fog_check(pso, psIr);
        }
        return;
    }
    const std::string psIr = dxil::disassemble(ps.data(), ps.size());
    if (!psIr.empty() && skyLog.load(std::memory_order_relaxed)) fog_check(pso, psIr);
    const dxil::EyeUvSamples reads = psIr.empty() ? dxil::EyeUvSamples{} : dxil::eye_uv_reads(psIr, uv);
    if (reads.lines.empty()) return;
    auto d = std::make_shared<DrawPipe>();
    d->hash = pso_hashes(pso);
    d->sources = dxil::eye_uv_sources(psIr, uv);
    d->uv = std::move(uv);
    int indexRows = 0;
    for (const dxil::EyeUvSource& src : d->sources) {
        if (!src.known) d->untied = "a sample's texture not traced to a register or an index";
        if (src.bindless && (src.cbSpace != d->uv.cbSpace || src.cbReg != d->uv.cbReg))
            d->untied = "a sample's index in another constant buffer than the eyes' rows";
        indexRows += src.bindless ? 1 : 0;
    }
    if (d->sources.size() > kSources || indexRows > static_cast<int>(kIndexRows))
        d->untied = "more samples at the eye's UV than are followed";
    bool current = false;  // (still the pipeline its twin was made for: not released, not made again at its address)
    AcquireSRWLockShared(&twinLock);
    if (const auto it = twins.find(pso); it != twins.end()) current = it->second == twin;
    ReleaseSRWLockShared(&twinLock);
    if (!current) return;
    static std::atomic<int> lines{0};
    const dxil::EyeUvShape& u = d->uv;
    if (lines.fetch_add(1) < 16)
        logf(
            "d3d12 multiview: sky eye: pipeline %p (vs %016llx ps %016llx) samples a map at its eye's screen UV (%s at "
            "register %d.%d, %zu sample(s), %d other use(s)); its eyes project with cb space%u b%u rows: left view %d "
            "%d %d %d proj %d %d %d, right view %d %d %d %d proj %d %d %d (%s)",
            static_cast<void*>(pso), static_cast<unsigned long long>(d->hash.first),
            static_cast<unsigned long long>(d->hash.second), u.name.c_str(), u.row, u.col, reads.lines.size(),
            reads.otherUses, u.cbSpace, u.cbReg, u.view[0][0], u.view[0][1], u.view[0][2], u.view[0][3], u.proj[0][0],
            u.proj[0][1], u.proj[0][2], u.view[1][0], u.view[1][1], u.view[1][2], u.view[1][3], u.proj[1][0],
            u.proj[1][1], u.proj[1][2], u.eyeOrder.c_str());
    const WorkGuard stillCurrent(pso);
    if (!stillCurrent.ok) return;
    AcquireSRWLockExclusive(&skyLock);
    draws[pso] = std::move(d);
    skyDrawsN.store(static_cast<uint32_t>(draws.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

void sky_grid_dispatch(List* l, ListState& s, UINT x, UINT y) {
    const std::shared_ptr<const GridPipe> g = find_in(grids, s.gamePso);
    if (!g) return;
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    const uint32_t slot = static_cast<uint32_t>(f % kSkySlots);
    // (the switch row copied too: a dispatch of the same shader drawing its other map says so there)
    const int rows[kGridRows] = {g->shape.originRow, g->shape.dxRow, g->shape.dyRow,
                                 g->shape.switched ? g->shape.switchRow : g->shape.originRow};
    const char* why = nullptr;
    const D3D12_GPU_VIRTUAL_ADDRESS va = root_cbv(l, s, true, g->shape.cbSpace, g->shape.cbReg, rows, kGridRows, why);
    int copy = -1, index = -1;
    std::vector<DescRecord> outs, ins;
    table_records(s, outs, ins);
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        Slot& sl = cap.slot[slot];
        if (sl.gridFrame != f && sl.eyeFrame != f && sl.fogFrame != f) sl = Slot{};
        if (sl.gridFrame != f) sl.gridDispatches = sl.gridCopied = 0;
        sl.gridFrame = f;
        index = static_cast<int>(sl.gridDispatches++);
        if (va && sl.gridCopied < kGridCopies) {
            copy = static_cast<int>(sl.gridCopied++);
            GridCopy& c = sl.copies[copy];
            const PassEntry tables = scan_tables(s.computeRoot, s.computeTables);
            c.w = tables.otherUavW, c.h = tables.otherUavH;
            c.groups[0] = x, c.groups[1] = y;
            c.va = va;
            c.outN = 0;
            for (const DescRecord& d : outs) {
                if (c.outN >= kCopyOutputs) break;
                const int k = c.outN++;
                c.out[k] = d.resource, c.outW[k] = d.w, c.outH[k] = d.h, c.outFormat[k] = d.format;
                c.outDim[k] = static_cast<uint8_t>(d.dim);
            }
            sl.threads[0] = g->threads[0], sl.threads[1] = g->threads[1];
            sl.cs = g->hash;
            sl.grid = g->shape;
        }
    }
    {
        std::vector<ID3D12Resource*> uavs;
        for (const DescRecord& d : outs) uavs.push_back(d.resource);
        DerivedFrom origin;
        const int place = copy >= 0 ? copy : index;  // (the grids line's dispatch number: its copy's)
        origin.from = place >= 0 && place < 32 ? 1u << place : 0, origin.cs = g->hash, origin.groups[0] = x,
        origin.groups[1] = y, origin.recs = &outs;
        derive(uavs, 0, s.gamePso, f, &origin);  // (the grid's maps: what the sky's samples must come from)
        note_writers(uavs, g->hash, x, y, index, f);
    }
    if (!va) return not_read("a ray grid's constants", why);
    if (copy < 0 || !cap_setup()) return;
    copy_rows(l, s, va, rows, kGridRows, slot, static_cast<uint32_t>(copy) * kGridCopyBytes, f);
}

void sky_eye_route(List* l, uint8_t route, uint8_t keep, bool byTwin) {
    skyRouteFor.store(nullptr, std::memory_order_relaxed);
    const uint64_t f = skyRouteFrame.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(cap.lock);
    Slot& sl = cap.slot[f % kSkySlots];
    if (sl.eyeFrame != f || sl.skyList != l) return;
    sl.route = route, sl.keep = keep, sl.byTwin = byTwin;
    if (route == kSkyRouteGroup) skyFlushFrame.store(f, std::memory_order_relaxed), skyFlushFor.store(l);
}
void sky_eye_flushed(List* l, uint8_t why) {
    skyFlushFor.store(nullptr, std::memory_order_relaxed);
    const uint64_t f = skyFlushFrame.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(cap.lock);
    Slot& sl = cap.slot[f % kSkySlots];
    if (sl.eyeFrame == f && sl.skyList == l && sl.flushWhy == 0xFF) sl.flushWhy = why;
}

void sky_any_dispatch(List* l, ListState& s, UINT x, UINT y) {
    if (!chainOpen.load(std::memory_order_relaxed)) {
        if (!own_maker(s.gamePso)) return;
        // (the walk closed: a right eye's version's maker still tells its writes, its textures seen made now)
        std::vector<DescRecord> uavRecs, srvRecs;
        table_records(s, uavRecs, srvRecs);
        watch_writes(l, uavRecs);
        const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
        std::lock_guard<std::mutex> lock(derivedLock);
        for (const DescRecord& d : uavRecs)
            for (auto& v : hops)
                for (HopEntry& e : v)
                    if (e.r == d.resource) e.frame = std::max(e.frame, f);
        return;
    }
    if (find_in(grids, s.gamePso)) return;
    std::vector<DescRecord> uavRecs, srvRecs;
    table_records(s, uavRecs, srvRecs);
    std::vector<ID3D12Resource*> uavs;
    for (const DescRecord& d : uavRecs) uavs.push_back(d.resource);
    watch_writes(l, uavRecs);  // (the state log: a write before this dispatch's outputs join the chain is the next's)
    const uint64_t cs = pso_hashes(s.gamePso).first;
    note_writers(uavs, cs, x, y, -1, frames.load(std::memory_order_relaxed) + 1);
    int lowest = 3;
    DerivedFrom origin;
    origin.cs = cs, origin.groups[0] = x, origin.groups[1] = y, origin.recs = &uavRecs, origin.pso = s.gamePso;
    for (const DescRecord& d : srvRecs) {
        HopEntry e;
        int h = -1;
        if (hop_entry(d.resource, e, h)) lowest = std::min(lowest, h), origin.from |= e.from;
    }
    // (a pass over the grid's map, or over its upscaling: its outputs, from the grid dispatches it read)
    if (lowest < 2) derive(uavs, lowest + 1, nullptr, 0, &origin);
}

namespace {
// (the own map, at each sky draw while the rows hold pairs) each pair's right version written this frame count by
// now and readable in a known order (as order_unknown, from the watch as recorded now): the game keeps a texture it
// uses in a frame alive until that frame ran, so ours read it no longer than the game's own use. Else this draw's
// slot gets no pair at once (the list isn't submitted yet), said once per reason; the next read lets the pair go.
// The lists that made a pair's right version readable on another direct list: at the sky list's submission that one
// must have gone earlier on the same queue (or earlier in the same call), in this frame count or later; else the sky
// list's slot gets no pair before it runs, and the next read lets the pair go.
struct OrderWait {
    List *sky = nullptr, *trans = nullptr;
    uint64_t frame = 0, transGen = 0;  // (transGen: the recording of `trans` that made it readable)
    uint32_t slot = 0;
};
struct Submitted {
    const void* list = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    uint64_t seq = 0, frame = 0, gen = 0;  // (gen: the recording submitted)
};
std::mutex orderLock;
OrderWait orderWait[16];
std::atomic<int> orderWaitN{0};
Submitted submitted[64];
uint64_t submitSeq = 0;
std::atomic<bool> orderRefused{false};
bool order_pending(List* sky, List* trans, uint64_t transGen, uint64_t f, uint32_t slot) {
    std::lock_guard<std::mutex> lock(orderLock);
    const int n = orderWaitN.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i)
        if (orderWait[i].sky == sky && orderWait[i].trans == trans && orderWait[i].frame == f &&
            orderWait[i].transGen == transGen)
            return true;
    if (n >= 16) return false;
    orderWait[n] =
        OrderWait{sky, trans, f, transGen, slot == UINT32_MAX ? frameSlot.load(std::memory_order_acquire) : slot};
    orderWaitN.store(n + 1, std::memory_order_relaxed);
    return true;
}
void own_draw_check(List* l, const ListState& s) {
    if (old_way(65536)) return;
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    const char* why = nullptr;
    for (int i = 0; i < 4 && !why; ++i) {
        ID3D12Resource *lt = pairTex[2 * i].load(std::memory_order_relaxed),
                       *rt = pairTex[2 * i + 1].load(std::memory_order_relaxed);
        if (!rt) continue;
        const Watch* wr = nullptr;
        const Watch* wl = nullptr;
        for (const Watch& w : watch) {
            if (w.r.load(std::memory_order_relaxed) == rt) wr = &w;
            if (w.r.load(std::memory_order_relaxed) == lt) wl = &w;
        }
        // (a pair whose left version isn't readable now isn't the one this draw reads: the game's sets in flight)
        if (wl && !(wl->state.load(std::memory_order_relaxed) & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)) continue;
        if (!wr) {
            why = "the right eye's version not followed any more";
            continue;
        }
        const uint32_t st = wr->state.load(std::memory_order_relaxed);
        List* tl = wr->tList.load(std::memory_order_relaxed);
        const uint64_t tf = wr->tFrame.load(std::memory_order_relaxed);
        const uint64_t rw = wr->wFrame.load(std::memory_order_relaxed),
                       lw = wl ? wl->wFrame.load(std::memory_order_relaxed) : f;
        if (!rw || rw < lw)  // (the left of the same set written later: the game no longer writes this right one)
            why = "the right eye's version not written since the left one was";
        else if (st == kStateUnknown || !(st & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
            why = "the right eye's version not readable at the sky's draw";
        else if (wr->kinds.load(std::memory_order_relaxed) & 2)
            why = "an enhanced barrier named the right eye's version";
        else if (tl && tl == l && tf == f) {
        } else if (old_way(4194304)) {  // (the control: the same list as the left's only, as before)
            if (!(wl && tl && tl == wl->tList.load(std::memory_order_relaxed) &&
                  tf == wl->tFrame.load(std::memory_order_relaxed)))
                why = "the right eye's version made readable on a list whose order against the sky's draw isn't known";
        } else if (!tl || wr->tType.load(std::memory_order_relaxed) != D3D12_COMMAND_LIST_TYPE_DIRECT || tf != f) {
            why = "the right eye's version not made readable on a direct list in this frame count";
        } else if (!order_pending(l, tl, wr->tGen.load(std::memory_order_relaxed), f, list_slot(s))) {
            why = "too many sky lists waiting for their order to be checked";
        }
    }
    if (!why) return;
    const uint32_t slot = list_slot(s);
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        rows_unpaired(static_cast<int>(slot == UINT32_MAX ? frameSlot.load(std::memory_order_acquire) : slot));
    }
    static std::mutex saidLock;
    static std::string whySaid;
    {
        std::lock_guard<std::mutex> lock(saidLock);
        if (whySaid == why) return;
        whySaid = why;
    }
    logf("d3d12 multiview: sky own map: no pair at a sky draw (list %p): %s: its frame slot's rows the game's index",
         static_cast<void*>(l), why);
}
}  // namespace

void sky_submit_booked(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    if (!orderWaitN.load(std::memory_order_relaxed) && !pairs_name(nullptr)) return;  // (no pair in force: nothing)
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    std::lock_guard<std::mutex> lock(orderLock);  // (forwarded now: a sky list checked later finds these earlier)
    for (UINT i = 0; i < n; ++i) {
        const uint64_t gen = state_of(reinterpret_cast<List*>(cmds[i])).recordGen;
        submitted[submitSeq % 64] = Submitted{cmds[i], q, submitSeq, f, gen}, ++submitSeq;
    }
}
void sky_submitted(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds) {
    if (!orderWaitN.load(std::memory_order_relaxed) && !pairs_name(nullptr)) return;  // (no pair in force: nothing)
    const bool direct = q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT;
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    std::vector<uint32_t> refuse;
    const char* why = nullptr;
    {
        std::lock_guard<std::mutex> lock(orderLock);
        for (UINT i = 0; i < n; ++i) {
            const void* L = cmds[i];
            for (int k = 0; k < orderWaitN.load(std::memory_order_relaxed);) {
                OrderWait& o = orderWait[k];
                if (o.frame + 8 < f) {  // (a list recorded and never submitted: forgotten)
                    orderWait[k] = orderWait[orderWaitN.load(std::memory_order_relaxed) - 1];
                    orderWaitN.fetch_sub(1, std::memory_order_relaxed);
                    continue;
                }
                if (o.sky != L) {
                    ++k;
                    continue;
                }
                // (that very recording of it: a list reset and recorded again is another; 33554432 any recording)
                const bool anyGen = old_way(33554432);
                bool before = false;
                for (UINT j = 0; j < i && !before; ++j)
                    before = cmds[j] == static_cast<const void*>(o.trans) &&
                             (anyGen || state_of(o.trans).recordGen == o.transGen);
                for (const Submitted& s : submitted)
                    before = before || (s.list == o.trans && s.queue == q && s.frame >= o.frame &&
                                        (anyGen || s.gen == o.transGen));
                before = before || old_way(8388608);  // (the tests' control: any order taken)
                if (!direct || !before) {
                    refuse.push_back(o.slot);
                    why = !direct ? "the sky's list submitted on a compute or copy queue"
                                  : "the list that made the right eye's version readable not submitted before the "
                                    "sky's on its queue";
                }
                const int last = orderWaitN.load(std::memory_order_relaxed) - 1;
                orderWait[k] = orderWait[last];
                orderWaitN.store(last, std::memory_order_relaxed);
            }
        }
    }
    if (refuse.empty()) return;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        for (const uint32_t slot : refuse) rows_unpaired(static_cast<int>(slot));
    }
    orderRefused.store(true, std::memory_order_relaxed);
    static std::atomic<int> submitSaid{0};
    if (submitSaid.fetch_add(1) < 4)
        logf("d3d12 multiview: sky own map: no pair at a submission: %s: its frame slot's rows the game's index", why);
}

namespace {
// A pipeline carrying the rule drawn without its measuring: it blocks the remap a while; said once per reason.
void unmeasured(const void* pso, const char* why) {
    AcquireSRWLockShared(&skyLock);
    const bool ruledHere = ruled.count(pso) != 0;
    ReleaseSRWLockShared(&skyLock);
    if (!ruledHere) return;
    bool say = false;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        Cap::Unmeasured& u = cap.unmeasured[pso];
        u.lastFrame = frames.load(std::memory_order_relaxed) + 1;
        if (u.said != why && cap.unmeasured.size() <= 64) u.said = why, say = true;
    }
    if (say)
        logf(
            "d3d12 multiview: sky eye fix: pipeline %p carries the sky rule but isn't measured (%s): the game's own "
            "sky "
            "for every view while it draws",
            pso, why);
}
}  // namespace

void sky_eye_draw(List* l, ListState& s) {
    const std::shared_ptr<const DrawPipe> d =
        skyDrawsN.load(std::memory_order_relaxed) ? find_in(draws, s.gamePso) : nullptr;
    if (ownInRows.load(std::memory_order_relaxed) && d) own_draw_check(l, s);
    if (!d) {
        if (skyRuledN.load(std::memory_order_relaxed))
            unmeasured(s.gamePso, "its shaders not read as a sky, or not yet");
        return;
    }
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    const uint32_t slot = static_cast<uint32_t>(f % kSkySlots);
    bool eyes = false, full = false;
    int pipe = -1;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        const Slot& sl = cap.slot[slot];
        const bool fresh = sl.eyeFrame != f;
        eyes = fresh;
        bool seen = false;
        for (int k = 0; !fresh && k < sl.pipeN; ++k) seen = seen || sl.pipes[k].pso == s.gamePso;
        if (!seen && (fresh ? 0 : sl.pipeN) < static_cast<int>(kPipes)) pipe = fresh ? 0 : sl.pipeN;
        full = !eyes && pipe < 0 && !seen;
        if (!eyes && pipe < 0 && !full) return;
    }
    if (full) return unmeasured(s.gamePso, "more sky pipelines in a frame than are followed");
    int rows[kEyeRows];
    for (int e = 0; e < 2; ++e) {
        for (int k = 0; k < 4; ++k) rows[e * 7 + k] = d->uv.view[e][k];
        for (int c = 0; c < 3; ++c) rows[e * 7 + 4 + c] = d->uv.proj[e][c];
    }
    if (s.renderPass && state_log_on())  // (the state log: its rows can't be read there, the summary says so)
        skyPassFrame.store(f, std::memory_order_relaxed);
    const char* why = nullptr;
    uint8_t visibility = 0;
    const D3D12_GPU_VIRTUAL_ADDRESS va = root_cbv(l, s, false, d->uv.cbSpace, d->uv.cbReg, rows, kEyeRows, why,
                                                  D3D12_SHADER_VISIBILITY_VERTEX, &visibility);
    if (!va) return not_read("the sky's eye rows", why), unmeasured(s.gamePso, why ? why : "its eye rows not read");
    if (!cap_setup()) return;
    // (each sample's texture as the draw binds it: a fixed register's resource read from its descriptor now, a bindless
    // index's row copied and its descriptor read from the bound table once the copy is back)
    PipeAt at;
    at.pso = s.gamePso, at.pipe = d, at.hash = d->hash, at.untied = d->untied;
    at.sources = static_cast<int>(std::min<size_t>(d->sources.size(), kSources));
    int indexRows[kIndexRows] = {}, n = 0;
    const std::shared_ptr<const RootShape> shape = shape_of(s.gfxRoot);
    bool indexed = false;
    for (const dxil::EyeUvSource& src : d->sources) indexed = indexed || src.bindless;
    if (indexed && visibility != D3D12_SHADER_VISIBILITY_ALL && at.untied.empty())
        at.untied = "the eyes' rows in a buffer the vertex shader alone sees (the samples' index may be another's)";
    for (int k = 0; k < at.sources && at.untied.empty() && at.miss.empty(); ++k) {
        const dxil::EyeUvSource& src = d->sources[static_cast<size_t>(k)];
        SourceAt& a = at.src[k];
        a.bindless = src.bindless;
        uint32_t off = 0;
        for (size_t p = 0; shape && p < shape->params.size() && p < 64 && a.param < 0; ++p)
            if (shape->params[p].table && s.gfxTables[p] &&
                srv_descriptor(shape->params[p], src.srvSpace, src.srvReg, off))
                a.param = static_cast<int>(p), a.table = s.gfxTables[p];
        if (a.param < 0) {
            at.miss = "a sample's texture isn't in a table bound at the draw";
            break;
        }
        a.shape = shape, a.rangeSpace = src.srvSpace, a.rangeLower = src.srvReg;
        if (a.bindless) {
            if (n >= static_cast<int>(kIndexRows)) {
                at.untied = "more indexed samples at the eye's UV than are followed";
                break;
            }
            a.rowAt = n, a.comp = src.comp;
            indexRows[n++] = src.row;
            continue;
        }
        DescRecord rec;
        if (census_descriptor(a.table + uint64_t(off) * viewStep.load(std::memory_order_relaxed), rec) && rec.kind == 1)
            a.fixed = rec.resource;
        else
            at.miss = "a sample's texture descriptor isn't one we follow";
    }
    at.copied = at.untied.empty() && at.miss.empty() && n > 0;
    at.indexRows = static_cast<uint32_t>(n);
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        Slot& sl = cap.slot[slot];
        if (eyes && sl.eyeFrame == f) eyes = false;  // (another thread's draw took this count's eye rows)
        if (eyes) {
            if (sl.gridFrame != f && sl.fogFrame != f) sl = Slot{};
            if (sl.eyeFrame != f) sl.pipeN = 0;
            sl.eyeFrame = f;
            sl.draw = d->hash;
            sl.uv = d->uv;
            cap.eyeOf[slot] = f;
        }
        if (pipe >= 0 && sl.eyeFrame == f && sl.pipeN < static_cast<int>(kPipes)) {
            pipe = sl.pipeN++;
            sl.pipes[pipe] = at;
            if (pipe == 0 && state_log_on()) {  // (the states the chain's textures are in at the sky's draw)
                for (int k = 0; k < kWatch; ++k) {
                    sl.watchR[k] = watch[k].r.load(std::memory_order_acquire),
                    sl.watchS[k] = watch[k].state.load(std::memory_order_relaxed);
                    Slot::WatchAt& a = sl.watchAt[k];
                    a.tList = watch[k].tList.load(std::memory_order_relaxed);
                    a.wList = watch[k].wList.load(std::memory_order_relaxed);
                    a.tType = watch[k].tType.load(std::memory_order_relaxed);
                    a.wType = watch[k].wType.load(std::memory_order_relaxed);
                    a.kinds = watch[k].kinds.load(std::memory_order_relaxed);
                    a.tBefore = watch[k].tBefore.load(std::memory_order_relaxed);
                    a.tFrame = watch[k].tFrame.load(std::memory_order_relaxed);
                    a.wFrame = watch[k].wFrame.load(std::memory_order_relaxed);
                }
                sl.skyList = l, sl.skyType = static_cast<uint8_t>(l->GetType());
                sl.route = 0xFF, sl.flushWhy = 0xFF;
                skyRouteFrame.store(f, std::memory_order_relaxed);
                skyRouteFor.store(l, std::memory_order_relaxed);  // (draws.cpp tells how it is drawn)
            }
        } else {
            pipe = -1;
        }
        cap.copiedMs = GetTickCount64();
        if (!cap.readMs) cap.readMs = cap.copiedMs;  // (the missing-stamp line counts from the first copy)
        if (!cap.readFrame || cap.copiedFrame + 2 < f) cap.readFrame = f;  // (copies again after none: count from here)
        cap.copiedFrame = f;
    }
    if (eyes) copy_rows(l, s, va, rows, kEyeRows, slot, kEyeAt, f);
    if (pipe >= 0 && at.copied)
        copy_rows(l, s, va, indexRows, static_cast<uint32_t>(n), slot,
                  kPipeAt + static_cast<uint32_t>(pipe) * kPipeBytes, f);
}

// (the log's haze) the first draw a frame of a scene pipeline reading by the view's own pixel: its offset and compare
// rows copied, the eyes' viewports noted.
void sky_fog_draw(List* l, ListState& s) {
    if (!skyFogsN.load(std::memory_order_relaxed)) return;
    const std::shared_ptr<const FogPipe> fp = find_in(fogs, s.gamePso);
    if (!fp) return;
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    const uint32_t slot = static_cast<uint32_t>(f % kSkySlots);
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        if (cap.slot[slot].fogFrame == f) return;
    }
    int rows[kFogRows + kIndexRows] = {fp->shape.offsetRow,
                                       fp->shape.compareRow >= 0 ? fp->shape.compareRow : fp->shape.offsetRow};
    uint32_t n = kFogRows;
    // (each sample's texture: a fixed register's read from its descriptor now, an index's row copied with the rows)
    SourceAt at[kSources];
    const int sources = static_cast<int>(std::min<size_t>(fp->shape.sources.size(), kSources));
    const std::shared_ptr<const RootShape> shape = shape_of(s.gfxRoot);
    for (int k = 0; k < sources; ++k) {
        const dxil::EyeUvSource& src = fp->shape.sources[static_cast<size_t>(k)];
        SourceAt& a = at[k];
        if (!src.known || (src.bindless && (src.cbSpace != fp->shape.cbSpace || src.cbReg != fp->shape.cbReg)))
            continue;
        uint32_t off = 0;
        for (size_t q = 0; shape && q < shape->params.size() && q < 64 && a.param < 0; ++q)
            if (shape->params[q].table && s.gfxTables[q] &&
                srv_descriptor(shape->params[q], src.srvSpace, src.srvReg, off))
                a.param = static_cast<int>(q), a.table = s.gfxTables[q];
        if (a.param < 0) continue;
        a.shape = shape, a.rangeSpace = src.srvSpace, a.rangeLower = src.srvReg, a.bindless = src.bindless;
        if (a.bindless) {
            if (n >= kFogRows + kIndexRows) {
                a.param = -1;
                continue;
            }
            a.rowAt = static_cast<int>(n), a.comp = src.comp;
            rows[n++] = src.row;
            continue;
        }
        DescRecord rec;
        if (census_descriptor(a.table + uint64_t(off) * viewStep.load(std::memory_order_relaxed), rec) && rec.kind == 1)
            a.fixed = rec.resource;
    }
    const char* why = nullptr;
    const D3D12_GPU_VIRTUAL_ADDRESS va =
        root_cbv(l, s, false, fp->shape.cbSpace, fp->shape.cbReg, rows, n, why, D3D12_SHADER_VISIBILITY_PIXEL);
    if (!va) return not_read("the haze's rows", why);
    if (!cap_setup()) return;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        Slot& sl = cap.slot[slot];
        if (sl.fogFrame == f) return;
        if (sl.gridFrame != f && sl.eyeFrame != f) sl = Slot{};
        sl.fogFrame = f;
        sl.fogHash = fp->hash;
        sl.fog = fp->shape;
        for (int k = 0; k < kSources; ++k) sl.fogSrc[k] = at[k];
        sl.fogSources = sources, sl.fogRowsN = n;
        sl.eyeX[0] = s.eyes[0].TopLeftX, sl.eyeX[1] = s.eyes[1].TopLeftX, sl.eyeW = s.eyes[0].Width;
        cap.fogOf[slot] = f;
    }
    copy_rows(l, s, va, rows, n, slot, kFogAt, f);
}

namespace {

// The remaps a frame asks for again (the measure, the grids line, the state log, the rows) made once: SkyRemapKeep.
thread_local SkyRemapKeep remapKeep;
SkyRemap remap_of(const SkyGrid& g, const SkyEyeProjection& e) {
    return remapKeep.get(g, e);
}

// The eye's projection from its copied rows: view value k = its row's x, y, z; projection rows' four components.
SkyEyeProjection eye_of(const uint8_t* p, const dxil::EyeUvShape& uv, int e) {
    SkyEyeProjection out;
    for (int k = 0; k < 4; ++k) {
        float r[4];
        std::memcpy(r, p + (e * 7 + k) * 16, sizeof(r));
        for (int c = 0; c < 3; ++c) out.view[k][c] = uv.view[e][k] >= 0 ? r[c] : 0.0;
    }
    for (int c = 0; c < 3; ++c) {
        float r[4];
        std::memcpy(r, p + (e * 7 + 4 + c) * 16, sizeof(r));
        for (int k = 0; k < 4; ++k) out.proj[c][k] = r[k];
    }
    return out;
}

// The left eye's own frustum as a grid (its map's UV the eye's): the fallback when no grid was measured.
bool left_eye_grid(const SkyEyeProjection& left, SkyGrid& own) {
    own.w = own.h = 2;
    SkyMat3 inv;
    if (!sky_inverse(sky_eye_matrix(left), inv)) return false;
    const SkyMat3 m = sky_multiply(inv, sky_uv_to_clip());
    for (int c = 0; c < 3; ++c) {
        own.origin[c] = m[c][0] * 0.25 + m[c][1] * 0.25 + m[c][2];
        own.dx[c] = m[c][0] * 0.5, own.dy[c] = m[c][1] * 0.5;
    }
    return true;
}

// The grid copies of a slot that are rays (their switch row says so, or the shader has none): how many, the first
// one's index; two that differ in their rows: -2 (which one the sky reads isn't known).
int ray_copy(const Slot& gs, const uint8_t* p, uint64_t f, uint32_t& rays) {
    rays = 0;
    int first = -1;
    for (uint32_t k = 0; k < gs.gridCopied; ++k) {
        const uint8_t* c = p + k * kGridCopyBytes;
        if (!stamped(c + kGridRows * 16, f)) continue;
        float sw[4];
        std::memcpy(sw, c + 3 * 16, sizeof(sw));
        const bool ray = !gs.grid.switched || ((sw[gs.grid.switchComp & 3] == 0.0f) == gs.grid.rayWhenZero);
        if (!ray) continue;
        ++rays;
        if (first < 0)
            first = static_cast<int>(k);
        else if (std::memcmp(c, p + first * kGridCopyBytes, 3 * 16) != 0)
            first = -2;  // (another grid's rays in the same count)
    }
    return first;
}

// The grid copy of `gs` whose outputs hold one of the sky's textures `tex`: its index; -3 a copy not of rays (its
// paraboloid's); -1 none.
int pick_copy(const Slot& gs, const uint8_t* gp, uint64_t gf, ID3D12Resource* const* tex) {
    for (uint32_t k = 0; k < gs.gridCopied && k < kGridCopies; ++k) {
        const uint8_t* c = gp + k * kGridCopyBytes;
        if (!stamped(c + kGridRows * 16, gf)) continue;
        float sw[4];
        std::memcpy(sw, c + 3 * 16, sizeof(sw));
        const bool ray = !gs.grid.switched || ((sw[gs.grid.switchComp & 3] == 0.0f) == gs.grid.rayWhenZero);
        const GridCopy& g = gs.copies[k];
        for (int o = 0; o < g.outN; ++o)
            for (int t = 0; t < kSources; ++t)
                if (tex[t] && tex[t] == g.out[o]) return ray ? static_cast<int>(k) : -3;
    }
    return -1;
}

// (the log's) every grid copy of a frame count against both eyes, its outputs, the one the sky reads and the chain.
std::string grids_line(const Slot& gs, const uint8_t* gp, uint64_t gf, const SkyEyeProjection (&eyes)[2], int chosen,
                       ID3D12Resource* tex, std::string& key) {
    std::string t = "d3d12 multiview: sky eye: grids: ";
    char one[700];
    key.clear();
    for (uint32_t k = 0; k < gs.gridCopied && k < kGridCopies; ++k) {
        const uint8_t* c = gp + k * kGridCopyBytes;
        if (!stamped(c + kGridRows * 16, gf)) continue;
        const GridCopy& g = gs.copies[k];
        float r[4][4];
        std::memcpy(r, c, sizeof(r));
        const bool ray = !gs.grid.switched || ((r[3][gs.grid.switchComp & 3] == 0.0f) == gs.grid.rayWhenZero);
        std::string verdict = "not of rays (its paraboloid)";
        SkyEdges e{};
        if (ray && g.w && g.h) {
            SkyGrid grid;
            for (int a = 0; a < 3; ++a) grid.origin[a] = r[0][a], grid.dx[a] = r[1][a], grid.dy[a] = r[2][a];
            grid.w = g.w, grid.h = g.h;
            SkyMeasure mm;
            mm.kind = SkyMeasure::kGrid;
            mm.edges = e = sky_edges(grid, eyes);
            for (int x = 0; x < 2; ++x) {
                const SkyRemap rm = remap_of(grid, eyes[x]);
                mm.ok[x] = rm.ok, mm.shift[x] = rm.shiftTexels;
            }
            verdict = sky_verdict_of(mm);
        }
        std::snprintf(one, sizeof(one),
                      "%sdispatch %u: %ux%u groups, map %ux%u, rows %.3f %.3f %.3f / %.4f %.4f %.4f / %.4f %.4f %.4f: "
                      "%s (grid edges %.2f %.2f %.2f %.2f); outputs",
                      k ? "; " : "", k, g.groups[0], g.groups[1], g.w, g.h, r[0][0], r[0][1], r[0][2], r[1][0], r[1][1],
                      r[1][2], r[2][0], r[2][1], r[2][2], verdict.c_str(), e.grid[0], e.grid[1], e.grid[2], e.grid[3]);
        t += one;
        for (int o = 0; o < g.outN; ++o) {
            std::snprintf(one, sizeof(one), " %p %ux%u fmt %d dim %d", static_cast<void*>(g.out[o]), g.outW[o],
                          g.outH[o], static_cast<int>(g.outFormat[o]), g.outDim[o]);
            t += one;
        }
        key += std::to_string(k) + (ray ? "r" : "p") + std::to_string(g.groups[0]) + "x" + std::to_string(g.groups[1]) +
               verdict + ";";
    }
    size_t n[3] = {};
    {
        std::lock_guard<std::mutex> lock(derivedLock);
        for (int h = 0; h < 3; ++h) n[h] = hops[h].size();
        std::snprintf(one, sizeof(one),
                      "; the sky reads %s (texture %p); chain: hop 0 %zu, hop 1 %zu, hop 2 %zu, left by age %u, by the "
                      "cap %u since the last line",
                      chosen >= 0    ? ("dispatch " + std::to_string(chosen) + "'s map").c_str()
                      : chosen == -3 ? "the paraboloid's map"
                                     : "none of their maps",
                      static_cast<void*>(tex), n[0], n[1], n[2], droppedAge, droppedCap);
        droppedAge = droppedCap = 0;
    }
    key += std::to_string(chosen);
    return t + one;
}

// One measurement (a frame count's): what was read, and the numbers the line gives.
// `want`: the grid copy whose map the sky reads (pick_copy), -3 a copy not of rays, -1 not told.
SkyMeasure measure(const Slot& sl, Slot* gridSlot, const uint8_t* gridBytes, uint64_t gf,
                   const SkyEyeProjection (&eyes)[2], SkyGrid& grid, int want = -1) {
    SkyMeasure m;
    uint32_t rays = 0;
    int k = gridSlot ? ray_copy(*gridSlot, gridBytes, gf, rays) : -1;
    const bool byTexture = !old_way(2) && k != -1;
    if (byTexture && want >= 0) k = want, m.chosen = want;
    if (!gridSlot || k == -1) {
        m.kind = SkyMeasure::kNoGrid;
        SkyGrid own;
        if (left_eye_grid(eyes[0], own)) m.edges = sky_edges(own, eyes);
        return m;
    }
    m.dispatches = gridSlot->gridDispatches, m.buffers = rays;
    m.gridEarlier = gridSlot != &sl;
    const GridCopy& c = gridSlot->copies[k < 0 ? 0 : k];
    gridSlot->w = c.w, gridSlot->h = c.h, gridSlot->groups[0] = c.groups[0], gridSlot->groups[1] = c.groups[1];
    gridSlot->rayGrids = rays;
    if (byTexture && want == -3) {
        m.kind = SkyMeasure::kGrid;
        m.ok[0] = m.ok[1] = false;
        m.why[0] = m.why[1] = "the sky reads the map of its writer's dispatch that isn't of rays (its paraboloid)";
        return m;
    }
    if (k == -2) {
        m.kind = SkyMeasure::kGrid;
        m.ok[0] = m.ok[1] = false;
        m.why[0] = m.why[1] = old_way(2) ? "rays of more than one grid in one frame count"
                                         : "grids of rays with other rows in one frame count, the sky's map written by "
                                           "none of them (which one it reads isn't known)";
        return m;
    }
    if (!c.w || !c.h) {
        m.kind = SkyMeasure::kNoSize;
        SkyGrid own;
        if (left_eye_grid(eyes[0], own)) m.edges = sky_edges(own, eyes);
        return m;
    }
    float r[3][4];
    std::memcpy(r, gridBytes + k * kGridCopyBytes, sizeof(r));
    for (int a = 0; a < 3; ++a) grid.origin[a] = r[0][a], grid.dx[a] = r[1][a], grid.dy[a] = r[2][a];
    grid.w = c.w, grid.h = c.h;
    m.kind = SkyMeasure::kGrid;
    m.edges = sky_edges(grid, eyes);
    for (int e = 0; e < 2; ++e) {
        const SkyRemap rm = remap_of(grid, eyes[e]);
        m.ok[e] = rm.ok, m.shift[e] = rm.shiftTexels, m.clamped[e] = rm.clampedPercent;
        if (!rm.ok) m.why[e] = rm.why;
    }
    return m;
}

// The rows the twins read from this measurement (the sky eye fix): an eye whose read is off by kSkyFitTexels or more
// gets its remap where the grid is understood (one eye's, or the centre's); every other case the game's read, said once
// on a change.
// A sky pipeline's samples at the eye's UV this frame count: 1 every texture on the grid's map (its index read from
// its copy, its descriptor from the table its draw bound), -1 one that isn't, 0 not told this time (a descriptor not
// followed: no verdict), -2 never told by its shape. `tex` the textures, `why` the reason.
// (the log's) what is known of a texture a sky sample reads that isn't the grid's map: its view, the chain, its writer.
std::string texture_story(ID3D12Resource* r, const DescRecord* rec, int row, int comp, uint32_t index) {
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;  // (ages from now, not from the slot read late)
    char t[420];
    int n = 0;
    if (rec)
        n += std::snprintf(t + n, sizeof(t) - n, " (its view: dim %d, %ux%u, format %d; index %u from row %d.%c)",
                           static_cast<int>(rec->dim), rec->w, rec->h, static_cast<int>(rec->format), index, row,
                           "xyzw"[comp & 3]);
    std::lock_guard<std::mutex> lock(derivedLock);
    const Dropped* d = nullptr;
    for (const Dropped& x : chainDropped)
        if (x.r == r && (!d || x.frame > d->frame)) d = &x;
    auto ago = [&](uint64_t at) {  // (from the frame count now)
        return f > at ? std::to_string(f - at) + " frame count(s) ago" : std::string("in this frame count");
    };
    if (d)
        n += std::snprintf(t + n, sizeof(t) - n, "; it left hop %d %s (%s)", d->hop, ago(d->frame).c_str(),
                           d->byCap ? "the cap" : "its age");
    else
        n += std::snprintf(t + n, sizeof(t) - n, "; never in the chain");
    if (const auto it = writers.find(r); it != writers.end())
        std::snprintf(
            t + n, sizeof(t) - n, "; last written by cs %016llx (%ux%u groups%s) %s",
            static_cast<unsigned long long>(it->second.cs), it->second.groups[0], it->second.groups[1],
            it->second.index >= 0 ? (", the grid writer's dispatch " + std::to_string(it->second.index)).c_str() : "",
            ago(it->second.frame).c_str());
    else
        std::snprintf(t + n, sizeof(t) - n, "; written by no compute dispatch seen");
    return t;
}

int resolve(const PipeAt& pa, const uint8_t* slotBytes, ID3D12Resource* (&tex)[kSources], std::string& why,
            std::string* story = nullptr, uint64_t f = 0, int pipeAt = 0) {
    if (!pa.untied.empty()) return why = pa.untied, -2;
    if (f && pipeAt == 0 && f >= missFrom.load(std::memory_order_relaxed) &&
        f <= missTo.load(std::memory_order_relaxed))  // (the tests' miss: the first pipeline's only)
        return why = "(the tests') its index not told", 0;
    if (!pa.miss.empty()) return why = pa.miss, oldVerdicts.load(std::memory_order_relaxed) ? -1 : 0;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    for (int k = 0; k < pa.sources; ++k) {
        const SourceAt& a = pa.src[k];
        ID3D12Resource* r = a.fixed;
        uint32_t index = 0;
        DescRecord rec;
        if (a.bindless) {
            std::memcpy(&index, slotBytes + a.rowAt * 16 + (a.comp & 3) * 4, sizeof(index));
            uint32_t off = 0;
            if (a.shape && a.param >= 0 &&
                srv_descriptor(a.shape->params[static_cast<size_t>(a.param)], a.rangeSpace, a.rangeLower + index,
                               off) &&
                census_descriptor(a.table + uint64_t(off) * step, rec) && rec.kind == 1)
                r = rec.resource;
            else
                return why = "a sample's texture at its index isn't a descriptor we follow",
                       oldVerdicts.load(std::memory_order_relaxed) ? -1 : 0;
        }
        tex[k] = r;
        if (!is_derived(r)) {
            char t[160];
            std::snprintf(t, sizeof(t), "a sample at the eye's UV reads texture %p, not one made from the grid's map",
                          static_cast<void*>(r));
            if (story && skyLog.load(std::memory_order_relaxed))
                *story = texture_story(r, a.bindless ? &rec : nullptr,
                                       pa.pipe && static_cast<size_t>(k) < pa.pipe->sources.size()
                                           ? pa.pipe->sources[static_cast<size_t>(k)].row
                                           : -1,
                                       a.comp, index);
            return why = t, -1;
        }
    }
    return 1;
}

// One read of a pipeline into its verdict; a line on a change.
void verdict_read(Cap::Verdict& v, const PipeAt& pa, int now, const std::string& reason, ID3D12Resource* const* tex,
                  uint64_t f, std::string& lines, const std::string& story = {}) {
    const bool old = oldVerdicts.load(std::memory_order_relaxed);
    const uint64_t ms = GetTickCount64();
    const uint32_t gen = hopsGen.load(std::memory_order_relaxed);
    const char* change = nullptr;
    v.hash = pa.hash, v.lastFrame = f;
    // (judged again quietly: said only if it comes out otherwise, or untied for another reason)
    if (v.state == 2 && !v.structural && !old && (ms >= v.untiedMs + kRejudgeMs || v.gen != gen))
        v.state = 0, v.good = v.bad = 0;
    if (now == -2 || (old && now == -1)) {
        if (v.state != 2) v.state = 2, v.structural = now == -2, v.why = reason;
    } else if (now == 1) {
        v.bad = 0, ++v.good;
        std::copy(tex, tex + kSources, std::begin(v.tex));
        if (v.state == 0 && v.good >= kConfirmReads) v.state = 1, v.heldFrom = 0;
    } else if (now == -1) {
        v.good = 0, ++v.bad;
        if (v.state == 1) {  // (its map remade, or another one: judged anew, the rows held meanwhile)
            v.state = 0, v.heldFrom = f;
            chainOpen.store(true, std::memory_order_relaxed);
            change = "its texture no longer the grid's map: judged anew, the last rows held a while";
        }
        if (v.state == 0 && v.bad >= kConfirmReads) v.state = 2, v.why = reason, v.untiedMs = ms, v.gen = gen;
    }
    if (!change && (v.state == 0 || (v.state == v.saidState && (v.state == 1 || v.why == v.saidWhy)))) return;
    v.saidState = v.state, v.saidWhy = v.why;
    char one[960];
    const char* what = v.state == 1   ? "tied: its samples at the eye's UV read the grid's map"
                       : v.state == 2 ? "untied: the game's own sky for it"
                                      : change;
    std::snprintf(one, sizeof(one),
                  "d3d12 multiview: sky eye fix: pipeline %p (vs %016llx ps %016llx): %s%s%s (texture %p)%s", pa.pso,
                  static_cast<unsigned long long>(pa.hash.first), static_cast<unsigned long long>(pa.hash.second), what,
                  v.state == 2 ? ": " : "", v.state == 2 ? v.why.c_str() : "",
                  static_cast<void*>(tex[0] ? tex[0] : v.tex[0]), v.state == 2 ? story.c_str() : "");
    lines += std::string(lines.empty() ? "" : "\n") + one;
}

// Every sky pipeline of this frame count judged; their verdicts' lines, and whether the rows may remap: 1 every
// pipeline drawn lately stands tied, 2 hold the last rows (a tied one judged anew lately), 0 not (`why` the first that
// blocks: undecided, untied, or carrying the rule unmeasured).
int judge(const Slot& sl, const uint8_t* p, uint64_t f, std::string& lines, std::string& why,
          ID3D12Resource* (*readTex)[kSources] = nullptr) {
    const bool check = readingCheck.load(std::memory_order_relaxed);
    for (int k = 0; k < sl.pipeN; ++k) {
        const PipeAt& pa = sl.pipes[k];
        const uint8_t* rows = p + kPipeAt + static_cast<uint32_t>(k) * kPipeBytes;
        if (pa.copied && !stamped(rows + pa.indexRows * 16, f)) continue;  // (not back: judged another frame)
        if (check && find_in(draws, pa.pso) != pa.pipe) continue;          // (released since, or made again)
        ID3D12Resource* tex[kSources] = {};
        std::string reason, story;
        const int now = resolve(pa, rows, tex, reason, &story, f, k);
        if (k == 0 && readTex) std::copy(std::begin(tex), std::end(tex), std::begin(*readTex));  // (the eye rows')
        Cap::Verdict& v = cap.verdicts[pa.pso];
        if (check && v.pipe != pa.pipe.get()) v = Cap::Verdict{}, v.pipe = pa.pipe.get();
        verdict_read(v, pa, now, reason, tex, f, lines, story);
        if (now == 1 && v.state == 1) touch(tex, pa.sources);
    }
    bool any = false, open = false;
    int result = 1;
    auto block = [&](const char* t) {
        if (result != 0) why = t;
        result = 0;
    };
    for (const auto& [pso, v] : cap.verdicts) {
        if (v.lastFrame + kActiveFrames < f) continue;
        any = true;
        open = open || v.state == 0;
        if (v.state == 1) continue;
        if (v.state == 0 && v.heldFrom && f < v.heldFrom + kHoldFrames) {
            if (result == 1) result = 2, why = "a tied pipeline judged anew: the last rows held";
            continue;
        }
        char t[240];
        std::snprintf(t, sizeof(t), "pipeline %p (ps %016llx) %s", pso, static_cast<unsigned long long>(v.hash.second),
                      v.state == 0 ? "has no verdict yet" : ("is untied: " + v.why).c_str());
        block(t);
    }
    if (!oldVerdicts.load(std::memory_order_relaxed))
        for (const auto& [pso, u] : cap.unmeasured) {
            if (u.lastFrame + kActiveFrames < f) continue;
            char t[240];
            std::snprintf(t, sizeof(t), "pipeline %p carries the sky rule unmeasured (%s)", pso, u.said.c_str());
            block(t);
        }
    if (!any) block("no sky pipeline judged yet");
    // (the walk open while the chain is learnt; one left open long backs off to a few frame counts every 300)
    bool walk = !any || open;
    if (!walk)
        cap.openSince = 0;
    else if (!cap.openSince)
        cap.openSince = f;
    else if (f > cap.openSince + 600 && f % 300 >= 30)
        walk = false;
    // (the state log on: the walk stays open, so a version no sky pipeline reads stays known; with the own map alone
    // the makers of its right versions keep theirs fresh: own_maker; 8192 closed as before)
    if (skyLog.load(std::memory_order_relaxed) && !old_way(8192)) walk = true;
    chainOpen.store(walk, std::memory_order_relaxed);
    return result;
}

// The haze line (the log's only): the view's offset and size the scene reads by, against each eye's pixels.
std::string fog_line(const Slot& sl, const uint8_t* p) {
    float off[4], cmp[4];
    std::memcpy(off, p + kFogAt, sizeof(off));
    std::memcpy(cmp, p + kFogAt + 16, sizeof(cmp));
    if (!(off[2] > 0) || !(off[3] > 0) || !(sl.eyeW > 0)) return {};
    double u[2][2];
    for (int e = 0; e < 2; ++e)
        u[e][0] = (sl.eyeX[e] - off[0]) / off[2], u[e][1] = (sl.eyeX[e] + sl.eyeW - off[0]) / off[2];
    const bool selects = sl.fog.compareRow >= 0;
    const bool screen = !selects || off[2] == cmp[sl.fog.compareComp & 3];
    const char* verdict = !screen ? "the size isn't the compared one: those samples take the other UV"
                          : u[1][0] >= 1.0 - 1e-3 && u[0][1] <= 1.0 + 1e-3
                              ? "the right eye's pixels lie past 1: it reads the map's last column (clamped)"
                          : u[0][0] > -1e-3 && u[1][1] < 1.0 + 1e-3 ? "both eyes within 0..1 (one map over both eyes)"
                                                                    : "each eye's own range";
    char line[600];
    std::snprintf(
        line, sizeof(line),
        "d3d12 multiview: sky eye: haze: ps %016llx reads %d sample(s) at (SV_Position - row %d.xy) / row "
        "%d.zw: row %d = %.1f %.1f %.1f %.1f%s; the left eye's pixels give u %.3f..%.3f, the right eye's "
        "%.3f..%.3f: %s",
        static_cast<unsigned long long>(sl.fogHash.second), sl.fog.samples, sl.fog.offsetRow, sl.fog.offsetRow,
        sl.fog.offsetRow, off[0], off[1], off[2], off[3],
        selects ? (screen ? ", equal to the compared row's (that UV taken)" : ", not the compared row's") : "", u[0][0],
        u[0][1], u[1][0], u[1][1], verdict);
    return line;
}

// The remap is the grid camera against the eye's: both turn with the head together (one eye's camera, or the centre
// between them), so a row made from one frame's pair stays right while the head turns until the eyes' fields of view
// change. `isTied` false: a sample isn't on the grid's map, `tieWhy` why (the game's read for both eyes).
std::string set_rows(const SkyMeasure& m, const SkyGrid& grid, const SkyEyeProjection (&eyes)[2], bool isTied,
                     const std::string& tieWhy) {
    if (!sky_eye_rule_asked()) return {};  // (the measuring alone: no twin reads the rows, nothing said of them)
    const std::string verdict = sky_verdict_of(m);
    const bool understood = isTied && m.kind == SkyMeasure::kGrid && m.ok[0] && m.ok[1] &&
                            (verdict.find("it is the left eye's") != std::string::npos ||
                             verdict.find("it is the right eye's") != std::string::npos ||
                             verdict.find("it is the centre's") != std::string::npos ||
                             verdict.find("the grid fits each eye") != std::string::npos);
    std::string text = "d3d12 multiview: sky eye fix: rows: ";
    bool any = false;
    for (int e = 0; e < 2; ++e) {
        const SkyRemap r = understood ? remap_of(grid, eyes[e]) : SkyRemap{};
        const bool remap = understood && r.ok && m.shift[e] >= kSkyFitTexels;
        for (int k = 0; k < 8; ++k) cap.h[e][k] = remap ? r.h[k] : 0.0f;
        any = any || remap;
        text += e ? ", right eye " : "left eye ";
        text += remap ? "remapped" : "the game's read";
        if (remap) {
            char past[96];
            std::snprintf(past, sizeof(past), " (%.0f%% of it past the grid, held at its edge)", m.clamped[e]);
            text += past;
        }
    }
    if (!understood)
        text += !isTied                         ? " (" + tieWhy + ": the game's own sky left as it is)"
                : m.kind == SkyMeasure::kNoGrid ? " (no ray grid read: the game's own sky left as it is)"
                : m.kind == SkyMeasure::kNoSize
                    ? " (the grid's map size not known: the game's own sky left as it is)"
                    : " (" + (m.ok[0] ? verdict : m.why[0]) + ": the game's own sky left as it is)";
    skyRemapping.store(any, std::memory_order_relaxed);
    // (said on a change, at most once a second: the latest then)
    const uint64_t ms = GetTickCount64();
    if (text == cap.rowsSaid || ms < cap.rowsMs + kSkySayEveryMs) return {};
    cap.rowsSaid = text, cap.rowsMs = ms;
    return text;  // (said by the caller, outside the lock)
}

// The line for an averaged measurement (whose verdict sky_verdict_of gives from the averaged numbers).
std::string line_of(const SkyMeasure& m, const Slot& gs) {
    char line[1200];
    const SkyEdges& e = m.edges;
    if (m.kind != SkyMeasure::kGrid) {
        std::snprintf(line, sizeof(line),
                      "d3d12 multiview: sky eye: %s: its map taken as the left eye's (eye 0's projection); edges in "
                      "the left eye's view (degrees, left right top bottom): left eye %.2f %.2f %.2f %.2f, right eye "
                      "%.2f %.2f %.2f %.2f",
                      m.kind == SkyMeasure::kNoSize
                          ? "grid: its rows read, its map's size isn't known (its UAV not in a table we follow: a root "
                            "UAV, or bindless)"
                      : skyGridsN.load() ? "no ray grid's constants read with the sky drawn (its writer known, its "
                                           "dispatch or buffer not read)"
                                         : "no ray grid's constants read with the sky drawn (no compute shader writes "
                                           "one by structure)",
                      e.eye[0][0], e.eye[0][1], e.eye[0][2], e.eye[0][3], e.eye[1][0], e.eye[1][1], e.eye[1][2],
                      e.eye[1][3]);
        return line;
    }
    char notes[256] = "";
    if (m.gridEarlier)
        std::snprintf(notes + std::strlen(notes), sizeof(notes) - std::strlen(notes),
                      "; the grid from the frame count before the sky's");
    if (m.buffers > 1 && m.chosen >= 0)
        std::snprintf(notes + std::strlen(notes), sizeof(notes) - std::strlen(notes),
                      "; %u grids of rays in one frame count: the one whose map the sky reads measured (dispatch %d)",
                      m.buffers, m.chosen);
    else if (m.buffers > 1 && m.ok[0])
        std::snprintf(notes + std::strlen(notes), sizeof(notes) - std::strlen(notes),
                      "; %u dispatches of its rays in one frame count with the same rows: one measured", m.buffers);
    for (int k = 0; k < 2; ++k)
        if (!m.ok[k])
            std::snprintf(notes + std::strlen(notes), sizeof(notes) - std::strlen(notes), "; %s eye refused: %s",
                          k ? "right" : "left", m.why[k].c_str());
    std::snprintf(line, sizeof(line),
                  "d3d12 multiview: sky eye: grid: %u dispatch(es) a frame count, %u of its rays (cs %016llx, %ux%u "
                  "groups of %ux%u, map %ux%u, cb space%u b%u rows %d/%d/%d); edges in the left eye's view (degrees, "
                  "left right top bottom, over %d frames): grid %.2f %.2f %.2f %.2f, left eye %.2f %.2f %.2f %.2f, "
                  "right eye %.2f %.2f %.2f %.2f; each eye's read off by left %.2f right %.2f map texels, past the "
                  "grid's outer texel centres left %.1f%% right %.1f%%%s: %s",
                  m.dispatches, m.buffers, static_cast<unsigned long long>(gs.cs), gs.groups[0], gs.groups[1],
                  gs.threads[0], gs.threads[1], gs.w, gs.h, gs.grid.cbSpace, gs.grid.cbReg, gs.grid.originRow,
                  gs.grid.dxRow, gs.grid.dyRow, m.frames, e.grid[0], e.grid[1], e.grid[2], e.grid[3], e.eye[0][0],
                  e.eye[0][1], e.eye[0][2], e.eye[0][3], e.eye[1][0], e.eye[1][1], e.eye[1][2], e.eye[1][3], m.shift[0],
                  m.shift[1], m.clamped[0], m.clamped[1], notes, sky_verdict_of(m));
    return line;
}

}  // namespace

namespace {
constexpr uint64_t kChangeWindowMs = 2000;
// The grid copy `k` of `gs` as its edges in the eyes' view (degrees): what the grid is, whichever dispatch wrote it.
bool copy_edges(const Slot& gs, const uint8_t* gp, int k, const SkyEyeProjection (&eyes)[2], double (&e)[4]) {
    const GridCopy& c = gs.copies[k];
    if (!c.w || !c.h) return false;
    float r[3][4];
    std::memcpy(r, gp + static_cast<uint32_t>(k) * kGridCopyBytes, sizeof(r));
    SkyGrid g;
    for (int a = 0; a < 3; ++a) g.origin[a] = r[0][a], g.dx[a] = r[1][a], g.dy[a] = r[2][a];
    g.w = c.w, g.h = c.h;
    const SkyEdges se = sky_edges(g, eyes);
    for (int i = 0; i < 4; ++i) e[i] = se.grid[i];
    return true;
}
GridId grid_id(const Slot& gs, const uint8_t* gp, int k, const SkyEyeProjection (&own)[2]);
bool same_grid(const GridId& a, const GridId& b);
bool same_edges(const double (&a)[4], const double (&b)[4]) {
    for (int i = 0; i < 4; ++i)
        if (std::fabs(a[i] - b[i]) > 0.5) return false;  // (degrees: a head's motion between two reads is less)
    return true;
}
GridId grid_id(const Slot& gs, const uint8_t* gp, int k, const SkyEyeProjection (&own)[2]) {
    GridId id;
    float r[3][4];
    std::memcpy(r, gp + static_cast<uint32_t>(k) * kGridCopyBytes, sizeof(r));
    auto dot = [&](int a, int b) {
        return double(r[a][0]) * r[b][0] + double(r[a][1]) * r[b][1] + double(r[a][2]) * r[b][2];
    };
    const double lo = std::sqrt(dot(0, 0)), lx = std::sqrt(dot(1, 1)), ly = std::sqrt(dot(2, 2));
    if (!(lo > 0 && lx > 0 && ly > 0)) return id;
    const double s[6] = {lo, lx, ly, dot(0, 1) / (lo * lx), dot(0, 2) / (lo * ly), dot(1, 2) / (lx * ly)};
    std::copy(std::begin(s), std::end(s), std::begin(id.shape));
    id.ok = true;
    id.edgesOk = copy_edges(gs, gp, k, own, id.edges);
    return id;
}
bool same_grid(const GridId& a, const GridId& b) {
    if (!a.ok || !b.ok) return false;
    for (int i = 0; i < 3; ++i)  // (lengths within 2%: a temporal AA's jitter of its origin is less)
        if (std::fabs(a.shape[i] - b.shape[i]) > 0.02 * std::max(a.shape[i], b.shape[i])) return false;
    for (int i = 3; i < 6; ++i)
        if (std::fabs(a.shape[i] - b.shape[i]) > 0.01) return false;
    return !a.edgesOk || !b.edgesOk || same_edges(a.edges, b.edges);
}
}  // namespace

namespace {
uint64_t ms_now() {
    return GetTickCount64();
}
// (the log's) a sample's texture from its copied rows (`rows`: where its index rows start) and its index; null: none
ID3D12Resource* source_texture(const SourceAt& a, const uint8_t* rows, uint32_t& index, std::string* view = nullptr) {
    index = UINT32_MAX;
    if (!a.bindless) return view ? *view = "a fixed register's view", a.fixed : a.fixed;
    if (!a.shape || a.param < 0 || a.rowAt < 0) return view ? *view = "its index not followed", nullptr : nullptr;
    std::memcpy(&index, rows + a.rowAt * 16 + (a.comp & 3) * 4, sizeof(index));
    uint32_t off = 0;
    DescRecord rec;
    const UINT step = viewStep.load(std::memory_order_relaxed);
    if (!srv_descriptor(a.shape->params[static_cast<size_t>(a.param)], a.rangeSpace, a.rangeLower + index, off))
        return view ? *view = "its index past the sky's range", nullptr : nullptr;
    const UINT64 gpu = a.table + uint64_t(off) * step;
    UINT slot = 0;
    const bool followed = heap_at_gpu(gpu, slot) != nullptr;
    if (!census_descriptor(gpu, rec) || rec.kind != 1) {
        if (view)
            *view = followed ? "heap slot " + std::to_string(slot) + ": no SRV recorded" : "a heap we don't follow";
        return nullptr;
    }
    if (view) {  // (the descriptor, and the view as the game made it)
        char t[160];
        std::snprintf(t, sizeof(t), "heap slot %u, SRV fmt %d dim %d mips %u", slot,
                      static_cast<int>(rec.hasDesc ? rec.srv.Format : rec.format),
                      rec.hasDesc ? static_cast<int>(rec.srv.ViewDimension) : -1, rec.mips);
        *view = t;
    }
    return rec.resource;
}
// (the own map) two SRV records made alike: the same view desc, and the same size, format, dimension, mips and
// samples of the resource as each was made
bool made_like(const DescRecord& a, const DescRecord& b) {
    return a.kind == 1 && b.kind == 1 && a.hasDesc == b.hasDesc &&
           (!a.hasDesc || std::memcmp(&a.srv, &b.srv, sizeof(a.srv)) == 0) && a.format == b.format && a.w == b.w &&
           a.h == b.h && a.dim == b.dim && a.mips == b.mips && a.samples == b.samples;
}
// (the lines) a view record: its view's format, dimension, mips, swizzle, its texture as made, its slot's stamp
std::string view_text(const DescRecord& r, uint32_t stamp) {
    char t[200];
    std::snprintf(t, sizeof(t), "SRV fmt %d dim %d mips %u swizzle 0x%x of a %ux%u fmt %d texture, stamp %u",
                  static_cast<int>(r.hasDesc ? r.srv.Format : r.format),
                  r.hasDesc ? static_cast<int>(r.srv.ViewDimension) : -1, r.mips,
                  r.hasDesc ? r.srv.Shader4ComponentMapping : 0u, r.w, r.h, static_cast<int>(r.format), stamp);
    return t;
}
// (the own map) the write stamp of the slot `index` of the range `a` names; 0: none kept or not found
uint32_t slot_stamp(const SourceAt& a, uint32_t index) {
    uint32_t off = 0;
    UINT base = 0;
    if (!a.bindless || !a.shape || a.param < 0 ||
        !srv_descriptor(a.shape->params[static_cast<size_t>(a.param)], a.rangeSpace, a.rangeLower + index, off))
        return 0;
    const std::shared_ptr<HeapRec> h =
        heap_at_gpu(a.table + uint64_t(off) * viewStep.load(std::memory_order_relaxed), base);
    return h && h->age && base < h->count ? h->age[base].load(std::memory_order_relaxed) : 0;
}
std::atomic<uint64_t> ownScans{0};  // (the tests: the own map's heap scans)
// (the log's) the index of `r`'s view in the bindless range `a` names: its heap's slots searched (a few hundred
// thousand at most, only when the line is said); -1: none. With `like` (the own map, never under cap's lock): every
// record of `r` there made like it, each counted only if its slot was written after `r` was made (a view of an
// earlier texture at the same address left out); of those the one nearest to `nearTo`. A slot of `r` made alike whose
// stamp isn't known, or `r`'s own stamp not known: none (`why`). `story` says what was looked at. 16384: the first
// record of `r`, as before.
int srv_index_of(const SourceAt& a, ID3D12Resource* r, std::string* why = nullptr, const DescRecord* like = nullptr,
                 uint32_t nearTo = 0, std::string* story = nullptr) {
    auto no = [&](const std::string& t) { return why ? *why = t, -1 : -1; };
    if (!a.bindless || !a.shape || a.param < 0 || !r) return no("no bindless range of the sky's");
    uint32_t off0 = 0;
    if (!srv_descriptor(a.shape->params[static_cast<size_t>(a.param)], a.rangeSpace, a.rangeLower, off0))
        return no("its range not in the sky's table");
    UINT base = 0;
    const std::shared_ptr<HeapRec> h = heap_at_gpu(a.table, base);
    if (!h) return no("the sky's table in no heap we follow");
    const UINT first = base + off0, last = std::min<UINT>(h->count, first + (1u << 20));
    const bool stamped = like && !old_way(16384);
    if (like) ownScans.fetch_add(1, std::memory_order_relaxed);
    const uint32_t made = stamped ? made_age(r) : 0;
    if (stamped && !made) return no("its stamp as made not known (made before the key, or not followed)");
    if (stamped && !h->age) return no("the sky's heap keeps no write stamps (made before the key)");
    UINT recorded = 0, of = 0, unlike = 0, older = 0, unknown = 0;
    int best = -1;
    std::string left;
    for (UINT k = first; k < last; ++k) {
        DescRecord rec;
        if (!rec_of(h->ids[k].load(std::memory_order_relaxed), rec)) continue;
        ++recorded;
        if (rec.kind != 1 || rec.resource != r) continue;
        if (!stamped) return static_cast<int>(k - first);
        ++of;
        const uint32_t stamp = h->age[k].load(std::memory_order_relaxed);
        const bool alike = made_like(*like, rec);
        if (!alike || (stamp && stamp <= made)) {
            ++(alike ? older : unlike);
            if (left.size() < 300)
                left +=
                    (left.empty() ? "" : "; ") + ("index " + std::to_string(k - first) + " (" + view_text(rec, stamp) +
                                                  (alike ? ", written before it was made)" : ")"));
            continue;
        }
        if (!stamp) {
            ++unknown;
            continue;
        }
        const int at = static_cast<int>(k - first);
        if (best < 0 || std::abs(at - static_cast<int>(nearTo)) < std::abs(best - static_cast<int>(nearTo))) best = at;
    }
    if (story) {
        char t[220];
        std::snprintf(t, sizeof(t),
                      "%u view(s) of it in the range (texture made at stamp %u): %u made otherwise, %u written "
                      "before it was made, %u with no stamp",
                      of, made, unlike, older, unknown);
        *story = t + (left.empty() ? std::string() : ": left out " + left);
    }
    if (unknown) return no("a view of it made alike with no write stamp");
    if (best >= 0) return best;
    return no(of ? "no view of it made like the read one's and written since it was made"
                 : "no view of it in slots " + std::to_string(first) + " to " + std::to_string(last) + " (" +
                       std::to_string(recorded) + " views recorded there)");
}
std::string dispatches_text(uint32_t from) {
    std::string t;
    for (int k = 0; k < 32; ++k)
        if (from >> k & 1) t += (t.empty() ? "dispatch " : " and ") + std::to_string(k);
    return t.empty() ? "no grid dispatch" : t;
}
// (the log's) what a texture is in the chain
std::string texture_text(ID3D12Resource* r) {
    HopEntry e;
    int hop = -1;
    char t[200];
    if (!r) return "no texture told";
    if (!hop_entry(r, e, hop)) {
        std::snprintf(t, sizeof(t), "texture %p: not made from the grid's maps", static_cast<void*>(r));
        return t;
    }
    std::snprintf(t, sizeof(t), "texture %p: hop %d, %ux%u fmt %d, from %s, last written in frame count %llu",
                  static_cast<void*>(r), hop, e.w, e.h, static_cast<int>(e.format), dispatches_text(e.from).c_str(),
                  static_cast<unsigned long long>(e.frame));
    return t;
}
// (the log's) the haze's samples: which textures they read
std::string haze_sources_line(const Slot& sl, const uint8_t* p) {
    if (!sl.fogSources) return {};
    std::string t = "d3d12 multiview: sky eye: haze: ps ";
    char h[24];
    std::snprintf(h, sizeof(h), "%016llx", static_cast<unsigned long long>(sl.fogHash.second));
    t += h;
    t += "'s samples by the view's pixel read";
    for (int k = 0; k < sl.fogSources; ++k) {
        uint32_t index = UINT32_MAX;
        ID3D12Resource* r = source_texture(sl.fogSrc[k], p + kFogAt, index);
        t += k ? "; " : " ";
        if (sl.fogSrc[k].bindless && index != UINT32_MAX) t += "index " + std::to_string(index) + " ";
        t += "(" + texture_text(r) + ")";
    }
    return t;
}
// (the log's) the chain's textures past the grid's own outputs, each its making dispatch, origin and the index of its
// view in the sky's bindless range (`a`; -1: not found there)
// (the chain's textures past the grid's outputs, cheaply: whether the lines would say something else)
std::string chain_key() {
    std::string key;
    std::lock_guard<std::mutex> lock(derivedLock);
    for (int h = 1; h < 3; ++h)
        for (const HopEntry& e : hops[h])
            key += std::to_string(reinterpret_cast<uintptr_t>(e.r)) + "/" + std::to_string(h) + "/" +
                   std::to_string(e.from) + ";";
    return key;
}
std::string chain_lines(const SourceAt* a) {
    std::vector<std::pair<int, HopEntry>> made;
    {
        std::lock_guard<std::mutex> lock(derivedLock);
        for (int h = 1; h < 3; ++h)
            for (const HopEntry& e : hops[h]) made.push_back({h, e});
    }
    std::string t;
    for (const auto& [h, e] : made) {
        char one[360];
        std::string why = "no bindless range of the sky's";
        const int index = a ? srv_index_of(*a, e.r, &why) : -1;
        std::snprintf(one, sizeof(one),
                      "d3d12 multiview: sky eye: chain: texture %p (%ux%u fmt %d dim %d, hop %d) made by cs %016llx "
                      "(%ux%u groups) from %s; its SRV index %s",
                      static_cast<void*>(e.r), e.w, e.h, static_cast<int>(e.format), e.dim, h,
                      static_cast<unsigned long long>(e.cs), e.groups[0], e.groups[1], dispatches_text(e.from).c_str(),
                      index >= 0 ? std::to_string(index).c_str() : ("not found: " + why).c_str());
        t += (t.empty() ? "" : "\n") + std::string(one);
    }
    return t;
}

// ---- the sky's own map per eye ([experiment] ace_multiview_sky_own_map) ----

// (the own map) the SRV view at `index` of the range `a`; false: none recorded there.
bool view_at(const SourceAt& a, uint32_t index, DescRecord& rec) {
    uint32_t off = 0;
    return a.bindless && a.shape && a.param >= 0 &&
           srv_descriptor(a.shape->params[static_cast<size_t>(a.param)], a.rangeSpace, a.rangeLower + index, off) &&
           census_descriptor(a.table + uint64_t(off) * viewStep.load(std::memory_order_relaxed), rec) && rec.kind == 1;
}
// (the own map) the eye a grid copy's rays are made for: 0 or 1 where its map is clearly that eye's (the other eye's
// read off by four times as much, and by kSkyFitTexels or more), -1 where it serves both alike or isn't of rays.
int copy_eye(const Slot& gs, const uint8_t* gp, uint64_t gf, uint32_t k, const SkyEyeProjection (&eyes)[2]) {
    if (k >= gs.gridCopied || k >= kGridCopies) return -1;
    const uint8_t* c = gp + k * kGridCopyBytes;
    const GridCopy& g = gs.copies[k];
    if (!stamped(c + kGridRows * 16, gf) || !g.w || !g.h) return -1;
    float r[4][4];
    std::memcpy(r, c, sizeof(r));
    if (gs.grid.switched && ((r[3][gs.grid.switchComp & 3] == 0.0f) != gs.grid.rayWhenZero)) return -1;
    SkyGrid grid;
    for (int a = 0; a < 3; ++a) grid.origin[a] = r[0][a], grid.dx[a] = r[1][a], grid.dy[a] = r[2][a];
    grid.w = g.w, grid.h = g.h;
    const SkyRemap a = remap_of(grid, eyes[0]), b = remap_of(grid, eyes[1]);
    if (!a.ok || !b.ok) return -1;
    const double lo = std::min(a.shiftTexels, b.shiftTexels), hi = std::max(a.shiftTexels, b.shiftTexels);
    if (hi < kSkyFitTexels || lo * 4 > hi) return -1;
    return a.shiftTexels < b.shiftTexels ? 0 : 1;
}
int single_dispatch(uint32_t from) {
    return from && !(from & (from - 1)) ? [from] {
        int k = 0;
        while (!(from >> k & 1)) ++k;
        return k;
    }()
                                        : -1;
}
bool watched_state(const Slot& sl, ID3D12Resource* r, uint32_t& state) {
    for (int k = 0; k < kWatch; ++k)
        if (sl.watchR[k] == r) return state = sl.watchS[k], state != kStateUnknown;
    return false;
}
// (the own map) the heap scans for the other versions' indices: asked under cap's lock, done after it (own_scans), each
// texture's result kept a second; a refusal asks again after that, or at once when what it asked for changes.
struct ScanAsk {
    ID3D12Resource* r = nullptr;
    UINT64 table = 0;
    uint32_t lower = 0, nearTo = 0;
    bool operator==(const ScanAsk& o) const {
        return r == o.r && table == o.table && lower == o.lower && nearTo == o.nearTo;
    }
};
struct ScanDone {
    ScanAsk ask;
    SourceAt a;
    DescRecord like{};
    int index = -1;
    bool done = false;
    std::string why, story;
    uint64_t ms = 0;
};
std::mutex scanLock;
std::vector<ScanDone> scans;  // (scanLock; at most kScansKept)
constexpr size_t kScansKept = 16;
constexpr uint64_t kScanEveryMs = 1000;
// The result asked for: true with it when done within the last second; else asked (once) and false.
bool scan_result(const ScanAsk& ask, const SourceAt& a, const DescRecord& like, ScanDone& out) {
    std::lock_guard<std::mutex> lock(scanLock);
    const uint64_t now = GetTickCount64();
    for (ScanDone& s : scans)
        if (s.ask == ask) {
            if (s.done && now < s.ms + kScanEveryMs) return out = s, true;
            if (s.done) s.done = false, s.a = a, s.like = like;  // (asked again)
            return false;
        }
    if (scans.size() >= kScansKept) scans.erase(scans.begin());
    ScanDone s;
    s.ask = ask, s.a = a, s.like = like;
    scans.push_back(s);
    return false;
}
// After cap's lock: the scans asked for, done.
void own_scans() {
    std::vector<ScanDone> todo;
    {
        std::lock_guard<std::mutex> lock(scanLock);
        for (const ScanDone& s : scans)
            if (!s.done) todo.push_back(s);
    }
    for (ScanDone& s : todo) {
        s.index = srv_index_of(s.a, s.ask.r, &s.why, &s.like, s.ask.nearTo, &s.story);
        s.done = true, s.ms = GetTickCount64();
        std::lock_guard<std::mutex> lock(scanLock);
        for (ScanDone& at : scans)
            if (at.ask == s.ask && !at.done) at = s;
    }
}
int watch_at(const Slot& sl, ID3D12Resource* r) {
    for (int k = 0; r && k < kWatch; ++k)
        if (sl.watchR[k] == r) return k;
    return -1;
}
// (the own map) the right version readable at the sky's draw with a known order: its last transition into a pixel
// shader's read state recorded on the sky's own list this frame count, or on the same list and frame count as the
// read version's (the game's own read of that one orders that list before the sky's). Else why not.
const char* order_unknown(const Slot& sl, ID3D12Resource* t, ID3D12Resource* rt, uint64_t f) {
    uint32_t rs = 0;
    const int kr = watch_at(sl, rt), kl = watch_at(sl, t);
    if (kr < 0 || !watched_state(sl, rt, rs)) return "the right eye's version's state at the sky's draw not known";
    if (!(rs & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
        return "the right eye's version not readable at the sky's draw";
    if (sl.watchAt[kr].kinds & 2) return "an enhanced barrier named the right eye's version";
    const Slot::WatchAt& r = sl.watchAt[kr];
    if (r.tList && r.tList == sl.skyList && r.tFrame == f) return nullptr;
    if (old_way(4194304)) {  // (the tests' control: the same list as the left's only, as before)
        if (kl >= 0 && r.tList && r.tList == sl.watchAt[kl].tList && r.tFrame == sl.watchAt[kl].tFrame) return nullptr;
        return "the right eye's version made readable on a list whose order against the sky's draw isn't known";
    }
    // (another direct list of this frame count: its order against the sky's list checked at their submission)
    if (r.tList && r.tType == D3D12_COMMAND_LIST_TYPE_DIRECT && r.tFrame == f) return nullptr;
    return "the right eye's version not made readable on a direct list in this frame count";
}
// (the own map, cap's lock held) a read's sky textures paired with the right eye's versions, every sample or the
// read counts as not paired: each sample's texture the left eye's version (made from the left eye's grid dispatch
// alone), exactly one other in the chain of the same hop, making shader, size, format and dimension, from the right
// eye's grid dispatch alone, last made in the same frame count, its view in the sky's range made like the left's and
// written after it was made (the left's slot too), readable at the sky's draw in a known order (checked each read for
// a pair in force), both textures' release followed. Empty: every sample paired; else "N of M reads not paired: ...".
std::string own_learn(const Slot& sl, const uint8_t* p, uint64_t f, const Slot* gs, const uint8_t* gp, uint64_t gf,
                      const SkyEyeProjection (&eyes)[2], std::string& found) {
    if (sl.pipeN <= 0) return "no sky drawn";
    const PipeAt& p0 = sl.pipes[0];
    if (!p0.copied || !stamped(p + kPipeAt + p0.indexRows * 16, f)) return "the sky's indices not read back";
    if (!gs) return "no grid read this frame count";
    int unpaired = 0;
    std::string whys;
    for (int k = 0; k < p0.sources; ++k) {
        const SourceAt& a = p0.src[k];
        uint32_t index = UINT32_MAX;
        ID3D12Resource* t = a.bindless ? source_texture(a, p + kPipeAt, index) : nullptr;
        const std::string why = [&]() -> std::string {
            if (!a.bindless) return "a sample of the sky's at a fixed register";
            if (a.rangeLower != 0)  // (the index the shader compares is the range's, not the register's)
                return "the sky's bindless range starts at register " + std::to_string(a.rangeLower) + ", not 0";
            if (!t) return "a sample's texture not told";
            for (int i = 0; i < cap.ownN; ++i) {  // (a pair in force: its state again at this read)
                Cap::OwnPair& o = cap.own[i];
                if (o.left != index || o.lt != t) continue;
                const char* lost = old_way(65536) ? nullptr : order_unknown(sl, t, o.rt, f);
                if (!lost && orderRefused.exchange(false))
                    lost = "the right eye's version made readable on a list submitted later or on another queue";
                if (!lost) return o.frame = f, std::string();
                char g[300];
                std::snprintf(g, sizeof(g), "d3d12 multiview: sky own map: let go: index %u's pair (index %u): %s",
                              o.left, o.right, lost);
                found += (found.empty() ? "" : "\n") + std::string(g);
                cap.own[i] = cap.own[--cap.ownN];
                ownMakers[i].store(ownMakers[cap.ownN].load(std::memory_order_relaxed), std::memory_order_relaxed);
                ownMakers[cap.ownN].store(nullptr, std::memory_order_relaxed);
                return lost;
            }
            HopEntry e;
            int hop = -1;
            if (!hop_entry(t, e, hop)) return "the sky's texture not made from the grid's maps";
            const int dl = single_dispatch(e.from);
            if (dl < 0) return "the sky's texture made from more than one grid dispatch, or none";
            if (copy_eye(*gs, gp, gf, static_cast<uint32_t>(dl), eyes) != 0)
                return "the sky's texture is from dispatch " + std::to_string(dl) + ", not clearly the left eye's grid";
            std::vector<HopEntry> versions;
            std::string seen;
            {
                std::lock_guard<std::mutex> lock(derivedLock);
                for (const HopEntry& c : hops[hop])
                    if (c.r != t && c.cs == e.cs && c.w == e.w && c.h == e.h && c.format == e.format &&
                        c.dim == e.dim && single_dispatch(c.from) >= 0 && single_dispatch(c.from) != dl) {
                        if (c.frame == e.frame)
                            versions.push_back(c);
                        else if (seen.size() < 120)
                            seen += " " + std::to_string(c.frame);
                    }
            }
            if (versions.empty())
                return "no right eye's version (same making shader, size and format, from another grid dispatch, "
                       "made in frame count " +
                       std::to_string(e.frame) + (seen.empty() ? "; none alike" : "; alike but made in" + seen) + ")";
            if (versions.size() > 1) return std::to_string(versions.size()) + " candidates for the right eye's version";
            const HopEntry& tw = versions[0];
            const int dr = single_dispatch(tw.from);
            if (copy_eye(*gs, gp, gf, static_cast<uint32_t>(dr), eyes) != 1)
                return "its twin is from dispatch " + std::to_string(dr) + ", not clearly the right eye's grid";
            DescRecord lv;
            if (!view_at(a, index, lv) || lv.resource != t) return "the read view moved while it was looked up";
            const uint32_t lstamp = slot_stamp(a, index), lmade = made_age(t);
            if (!old_way(16384) && (!lstamp || !lmade || lstamp <= lmade))
                return "the read view's slot " + std::to_string(index) + " not written since its texture was made (" +
                       view_text(lv, lstamp) + ", texture made at stamp " + std::to_string(lmade) + ")";
            // (its state first: a pair refused for it asks for no heap scan; 1048576 the scan first, as before)
            if (!old_way(1048576) && !old_way(65536))
                if (const char* lost = order_unknown(sl, t, tw.r, f)) return lost;
            ScanAsk ask;
            ask.r = tw.r, ask.table = a.table, ask.lower = a.rangeLower, ask.nearTo = index;
            ScanDone sd;
            if (!scan_result(ask, a, lv, sd)) return "the right eye's view being looked up (once a second at most)";
            if (sd.index < 0)
                return "the right eye's version has no view to pair (" + sd.why +
                       (sd.story.empty() ? "" : "; " + sd.story) + ")";
            DescRecord rv;
            const uint32_t right = static_cast<uint32_t>(sd.index);
            if (!view_at(a, right, rv) || rv.resource != tw.r)
                return "the right eye's view at index " + std::to_string(right) + " changed since it was looked up";
            const uint32_t rstamp = slot_stamp(a, right), rmade = made_age(tw.r);
            if (!made_like(lv, rv) || (!old_way(16384) && (!rstamp || !rmade || rstamp <= rmade)))
                return "the right eye's view is not made like the left's or older than its texture (index " +
                       std::to_string(index) + ": " + view_text(lv, lstamp) + "; index " + std::to_string(right) +
                       ": " + view_text(rv, rstamp) + ", texture made at stamp " + std::to_string(rmade) + ")";
            if (const char* lost = old_way(65536) ? nullptr : order_unknown(sl, t, tw.r, f)) return lost;
            // (followed since made, never a call into a texture here: it may be gone by this read)
            if (!is_followed(t) || !is_followed(tw.r)) return "a texture's release not followed (made before the key)";
            if (placedDrops.load(std::memory_order_relaxed) >= 2 && !old_way(67108864) &&
                (is_placed(t) || is_placed(tw.r)))
                return "placed textures no longer paired this session (their memory aliased twice)";
            Cap::OwnPair np;
            np.left = index, np.right = right, np.lt = t, np.rt = tw.r, np.range = a, np.frame = f;
            int at = cap.ownN < 4 ? cap.ownN++ : 0;
            for (int i = 0; i < cap.ownN; ++i)
                if (cap.own[i].frame < cap.own[at].frame) at = i;
            cap.own[at] = np;
            ownMakers[at].store(tw.pso, std::memory_order_relaxed);
            own_maker_keep(tw.pso);
            aliasSaid.store(false, std::memory_order_relaxed);  // (a new episode: an aliasing drop said again)
            char t2[700];
            std::snprintf(t2, sizeof(t2),
                          "d3d12 multiview: sky own map: paired: index %u (texture %p, dispatch %d's, the left eye's; "
                          "%s) with index %u (texture %p, dispatch %d's, the right eye's; %s; made in frame count "
                          "%llu): the right eye and its focus view read it",
                          index, static_cast<void*>(t), dl, view_text(lv, lstamp).c_str(), right,
                          static_cast<void*>(tw.r), dr, view_text(rv, rstamp).c_str(),
                          static_cast<unsigned long long>(e.frame));
            found += (found.empty() ? "" : "\n") + std::string(t2);
            return {};
        }();
        if (why.empty()) continue;
        ++unpaired;
        whys += (whys.empty() ? "" : "; ") +
                ("read " + std::to_string(k) + (index != UINT32_MAX ? " (index " + std::to_string(index) + ")" : "") +
                 ": " + why);
    }
    return unpaired ? std::to_string(unpaired) + " of " + std::to_string(p0.sources) + " reads not paired: " + whys
                    : std::string();
}
// (the own map, each frame's rows) the pairs that no longer hold let go: both textures still alive and in the chain,
// the right one made no earlier than the left, their views where they were. Cap's lock held. The lines said.
std::string own_check() {
    std::string goneSay;
    for (int i = 0; i < cap.ownN;) {
        const Cap::OwnPair& o = cap.own[i];
        HopEntry le, re;
        int lh = -1, rh = -1;
        DescRecord lv, rv;
        const char* why = nullptr;
        // (liveness where resources are followed; else a released one shows as its view or its chain entry gone)
        if (!is_followed(o.lt) || !is_followed(o.rt))  // (both followed since made: released, gone from the set)
            why = "a texture released";
        else if (!hop_entry(o.lt, le, lh) || !hop_entry(o.rt, re, rh))
            why = "a texture no longer made from the grid's maps";
        else if (re.frame < le.frame)
            why = "the right eye's version not made since the left's was";
        char frames2[64] = "";
        if (why && lh >= 0 && rh >= 0)
            std::snprintf(frames2, sizeof(frames2), " (frame counts %llu and %llu)",
                          static_cast<unsigned long long>(le.frame), static_cast<unsigned long long>(re.frame));
        else if (!view_at(o.range, o.left, lv) || lv.resource != o.lt || !view_at(o.range, o.right, rv) ||
                 rv.resource != o.rt)
            why = "a view of theirs changed";
        if (!why) {
            ++i;
            continue;
        }
        char t[240];
        std::snprintf(t, sizeof(t), "d3d12 multiview: sky own map: let go: index %u's pair (index %u): %s%s", o.left,
                      o.right, why, frames2);
        goneSay += (goneSay.empty() ? "" : "\n") + std::string(t);
        cap.own[i] = cap.own[--cap.ownN];
        ownMakers[i].store(ownMakers[cap.ownN].load(std::memory_order_relaxed), std::memory_order_relaxed);
        ownMakers[cap.ownN].store(nullptr, std::memory_order_relaxed);
    }
    return goneSay;
}

// ---- the state log: what the own map meets in the game (ace_multiview_sky_eye_log, or the own map asked) ----

const char* list_type_name(uint8_t t) {
    switch (t) {
        case D3D12_COMMAND_LIST_TYPE_DIRECT:
            return "direct";
        case D3D12_COMMAND_LIST_TYPE_BUNDLE:
            return "bundle";
        case D3D12_COMMAND_LIST_TYPE_COMPUTE:
            return "compute";
        case D3D12_COMMAND_LIST_TYPE_COPY:
            return "copy";
        default:
            return "unknown";
    }
}
std::string hex_state(uint32_t s) {
    char h[16];
    std::snprintf(h, sizeof(h), "0x%x", s);
    return h;
}
const char* const kRouteNames[kSkyRoutes] = {
    "not doubled (the game's pipeline draws it)", "doubled (one draw of the twin for all four views)",
    "split (the eyes, then the focus views at once)",
    "grouped (the eyes drawn at the call, the focus views replayed at the group's flush)",
    "kept per draw (the eyes, then the focus views at once)"};
// (the state log) one watched texture's state at the sky's draw and how that is known; `key` gets the answers
std::string state_text(const Slot& sl, ID3D12Resource* r, uint64_t f, std::string& key, uint32_t& state) {
    state = kStateUnknown;
    const int k = watch_at(sl, r);
    if (k < 0) return key += "u;", "not watched (not past the grid's own outputs, or not yet)";
    const Slot::WatchAt& a = sl.watchAt[k];
    state = sl.watchS[k];
    std::string how;
    if (!a.tFrame)
        how = "no transition recorded since it was watched (the state it was made in, not followed here)";
    else
        how = std::string("its last transition ") + hex_state(a.tBefore) + " -> " + hex_state(state) + " on " +
              (a.tList == sl.skyList ? "the sky's list" : "another list") + " (" + list_type_name(a.tType) + ", " +
              (a.tFrame == f ? "this frame count" : "frame count " + std::to_string(a.tFrame)) + ")";
    const char* kinds = a.kinds == 0 ? "none" : a.kinds == 1 ? "legacy" : a.kinds == 2 ? "enhanced" : "legacy and enhanced";
    std::string writes = !a.wFrame ? std::string("no UAV write by a dispatch seen")
                                   : std::string("last written by a dispatch on ") +
                                         (a.wList == sl.skyList ? "the sky's list" : "another list") + " (" +
                                         list_type_name(a.wType) + ", " +
                                         (a.wFrame == f ? "this frame count" : "frame count " + std::to_string(a.wFrame)) + ")";
    char t[96];
    std::snprintf(t, sizeof(t), "%x/%d/%d/%d/%d/%d/%d;", state, a.tFrame ? 1 : 0, a.tList == sl.skyList, a.tType,
                  a.kinds, a.wList == sl.skyList, a.wType);
    key += t;
    return "state " + (state == kStateUnknown ? std::string("not known") : hex_state(state)) + " at the sky's draw (" +
           how + "); barriers seen on it: " + kinds + "; " + writes;
}
// (the state log) the lines for the first sky pipeline's read, their key (no texture or index: the game's sets in
// flight rotate them each frame), and what the own map would meet (empty: it would pair).
std::string state_lines(const Slot& sl, const uint8_t* p, uint64_t f, const Slot* gs, const uint8_t* gp, uint64_t gf,
                        const SkyEyeProjection (&eyes)[2], bool full, std::string& key, std::string& would) {
    std::string out;
    auto add = [&](const std::string& s) { out += (out.empty() ? "" : "\n") + ("d3d12 multiview: sky state: " + s); };
    char t[480];
    if (sl.pipeN <= 0) return key = "none", would = "no sky drawn", out;
    const PipeAt& p0 = sl.pipes[0];
    if (!p0.copied || !stamped(p + kPipeAt + p0.indexRows * 16, f))
        return key = "noidx", would = "the sky's indices not read back", out;
    for (int k = 0; k < p0.sources; ++k) {
        const SourceAt& a = p0.src[k];
        key += "s" + std::to_string(k) + ":";
        if (!a.bindless) {
            key += "fixed;";
            add("sample " + std::to_string(k) + ": a fixed register (" + texture_text(a.fixed) + ")");
            if (would.empty()) would = "a sample of the sky's at a fixed register";
            continue;
        }
        uint32_t index = UINT32_MAX;
        ID3D12Resource* tex = source_texture(a, p + kPipeAt, index);
        HopEntry e;
        int hop = -1;
        if (!tex || !hop_entry(tex, e, hop)) {
            key += tex ? "nochain;" : "notold;";
            add("sample " + std::to_string(k) + ": both eyes read index " + std::to_string(index) + " (" +
                texture_text(tex) + ")");
            if (would.empty()) would = tex ? "the sky's texture not made from the grid's maps" : "a sample's texture not told";
            continue;
        }
        const int dl = single_dispatch(e.from);
        const int el = gs && dl >= 0 ? copy_eye(*gs, gp, gf, static_cast<uint32_t>(dl), eyes) : -1;
        // (its other eye's version: as own_learn looks for it)
        std::vector<HopEntry> versions;
        int alike = 0;
        {
            std::lock_guard<std::mutex> lock(derivedLock);
            for (const HopEntry& c : hops[hop])
                if (c.r != tex && c.cs == e.cs && c.w == e.w && c.h == e.h && c.format == e.format && c.dim == e.dim &&
                    single_dispatch(c.from) >= 0 && single_dispatch(c.from) != dl)
                    (c.frame == e.frame ? (versions.push_back(c), alike) : ++alike);
        }
        const char* eyeName[3] = {"neither eye's clearly", "the left eye's", "the right eye's"};
        std::snprintf(t, sizeof(t),
                      "sample %d: both eyes read index %u (texture %p, hop %d, %ux%u fmt %d dim %d, cs %016llx, %ux%u "
                      "groups, from grid dispatch %d: %s, made in frame count %llu)",
                      k, index, static_cast<void*>(tex), hop, e.w, e.h, static_cast<int>(e.format), e.dim,
                      static_cast<unsigned long long>(e.cs), e.groups[0], e.groups[1], dl, eyeName[el + 1],
                      static_cast<unsigned long long>(e.frame));
        add(t);
        key += std::to_string(hop) + "/" + std::to_string(dl) + "/" + std::to_string(el) + "/";
        uint32_t ls = 0;
        std::string lkey;
        add("sample " + std::to_string(k) + ": the read version's " + state_text(sl, tex, f, lkey, ls));
        key += lkey;
        if (versions.size() != 1) {
            const std::string why = versions.empty()
                                        ? "no other eye's version (same making shader, size, format and dimension, "
                                          "from another grid dispatch, made in the same frame count; " +
                                              std::to_string(alike) + " alike but made in another)"
                                        : std::to_string(versions.size()) + " candidates for the other eye's version";
            key += "v" + std::to_string(versions.size()) + ";";
            add("sample " + std::to_string(k) + ": other eye's version: none for certain: " + why);
            if (would.empty()) would = why;
            continue;
        }
        const HopEntry& tw = versions[0];
        const int dr = single_dispatch(tw.from);
        const int er = gs ? copy_eye(*gs, gp, gf, static_cast<uint32_t>(dr), eyes) : -1;
        const bool sameGroups = tw.groups[0] == e.groups[0] && tw.groups[1] == e.groups[1];
        int rightIndex = -1;
        std::string iwhy = "not looked up";
        DescRecord lv, rv;
        bool viewsOk = false;
        if (full) {
            rightIndex = srv_index_of(a, tw.r, &iwhy);
            viewsOk = rightIndex >= 0 && view_at(a, index, lv) && view_at(a, static_cast<uint32_t>(rightIndex), rv);
        }
        std::snprintf(t, sizeof(t),
                      "sample %d: other eye's version: texture %p from grid dispatch %d (%s), the same making shader, "
                      "size, format and dimension, %ux%u groups (%s the read one's), made in frame count %llu; its view "
                      "in the sky's range: %s",
                      k, static_cast<void*>(tw.r), dr, eyeName[er + 1], tw.groups[0], tw.groups[1],
                      sameGroups ? "written whole as" : "NOT as", static_cast<unsigned long long>(tw.frame),
                      rightIndex >= 0 ? ("index " + std::to_string(rightIndex) +
                                         (viewsOk ? " (mips " + std::to_string(rv.mips) + ", the read one's " +
                                                      std::to_string(lv.mips) + ")"
                                                : std::string()))
                                            .c_str()
                                      : ("none: " + iwhy).c_str());
        add(t);
        key += "v1/" + std::to_string(dr) + "/" + std::to_string(er) + "/" + std::to_string(sameGroups) + "/";
        uint32_t rs = 0;
        std::string rkey;
        add("sample " + std::to_string(k) + ": the other eye's version's " + state_text(sl, tw.r, f, rkey, rs));
        key += rkey;
        if (would.empty()) {
            if (el != 0 || er != 1)
                would = "the versions not clearly the left eye's and the right eye's grids";
            else if (rs == kStateUnknown)
                would = "the right eye's version never seen in a read state (no transition recorded)";
            else if (!(rs & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
                would = "the right eye's version in state " + hex_state(rs) +
                        " at the sky's draw, not readable by a pixel shader";
        }
    }
    const bool routed = sl.route < kSkyRoutes;
    std::snprintf(
        t, sizeof(t),
        "the sky's draw: on list %p (%s); inside a render pass: no; aliasing barriers %llu, for placed pairs %llu; "
        "%s%s%s%s",
        static_cast<void*>(sl.skyList), list_type_name(sl.skyType),
        static_cast<unsigned long long>(aliasingSeen.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(aliasingPlaced.load(std::memory_order_relaxed)),
        routed ? kRouteNames[sl.route] : "how it was drawn not told",
        sl.route == kSkyRouteKept
            ? (std::string(", because: ") + kGroupKeepNames[sl.keep < kKeeps ? sl.keep : 0]).c_str()
            : "",
        sl.route == kSkyRouteGroup
            ? (sl.flushWhy < kGrpWhys ? (std::string("; its group flushed by ") + kGroupWhyNames[sl.flushWhy]).c_str()
                                      : "; its group's flush not seen")
            : "",
        routed && sl.route != kSkyRouteGame
            ? (sl.byTwin ? "; its eyes drawn by the twin" : "; its eyes drawn by the game's pipeline")
            : "");
    add(t);
    key += "r" + std::to_string(sl.route) + "/" + std::to_string(sl.keep) + "/" + std::to_string(sl.flushWhy) + "/" +
           std::to_string(sl.byTwin) + "/" + list_type_name(sl.skyType);
    return out;
}
}  // namespace

namespace {
// One read's grid against the reads before (what it is: grid_id), for the sky's change check. True: refused (its grid
// goes back and forth); `hold`: the last rows held a few reads after a change; `say`: a line; `why` the refusal's.
struct ChangeIn {
    const void* writer = nullptr;
    uint64_t writerGen = 0;  // (one more each time the grid writer changes, or is made again at its old address)
    std::pair<uint64_t, uint64_t> draw{};
    int chosen = -1;
    GridId id;
    double edges[4] = {};
    uint64_t ms = 0;
};
bool change_track(const ChangeIn& in, bool& hold, std::string& say, std::string& why) {
    const bool restart = old_way(1024) ? cap.chosenWriter != in.writer : cap.chosenWriterGen != in.writerGen;
    if (restart || (old_way(16) && cap.chosenDraw != in.draw)) {
        // (made again there: against the last writer seen, a read while it was let go between them too)
        const bool sameAddress = old_way(2048)
                                     ? cap.haveLast && cap.chosenWriter == in.writer
                                     : in.writer == cap.lastWriterSeen && in.writerGen != cap.lastWriterSeenGen;
        if (restart && in.writer && sameAddress) {
            char t[200];
            std::snprintf(t, sizeof(t),
                          "d3d12 multiview: sky eye fix: the grid writer at %p is another pipeline made at its "
                          "address: the sky's change check starts again",
                          in.writer);
            say = t;
        }
        cap.haveLast = false, cap.alternating = false, cap.changeMs.clear(), cap.changeHold = 0, cap.changeSayMs = 0;
    }
    cap.chosenWriter = in.writer, cap.chosenWriterGen = in.writerGen, cap.chosenDraw = in.draw;
    if (in.writer) cap.lastWriterSeen = in.writer, cap.lastWriterSeenGen = in.writerGen;
    const bool changed = cap.haveLast && (old_way(64)    ? in.chosen != cap.lastChosen
                                          : old_way(256) ? !same_edges(in.edges, cap.lastEdges)
                                                         : !same_grid(in.id, cap.lastId));
    cap.lastId = in.id;
    if (changed) {
        cap.changeMs.push_back(in.ms);
        while (!cap.changeMs.empty() && cap.changeMs.front() + kChangeWindowMs < in.ms)
            cap.changeMs.erase(cap.changeMs.begin());
        char t[400];
        if (cap.changeMs.size() >= 3 && !cap.alternating) {
            cap.alternating = true;
            std::snprintf(t, sizeof(t),
                          "d3d12 multiview: sky eye fix: the sky's grid changes back and forth (%zu changes in 2 s, "
                          "dispatch %d and %d): the game's own sky until it settles",
                          cap.changeMs.size(), cap.lastChosen, in.chosen);
            if (in.ms >= cap.changeSayMs + kSkySayEveryMs) say = t, cap.changeSayMs = in.ms;
        } else if (!cap.alternating) {
            cap.changeHold = static_cast<int>(kSkyLag) + 1;
            std::snprintf(
                t, sizeof(t),
                "d3d12 multiview: sky eye fix: the sky's grid changed (dispatch %d, its edges %.2f %.2f %.2f "
                "%.2f; before dispatch %d, %.2f %.2f %.2f %.2f): the last rows held a few frames, then its own",
                in.chosen, in.edges[0], in.edges[1], in.edges[2], in.edges[3], cap.lastChosen, cap.lastEdges[0],
                cap.lastEdges[1], cap.lastEdges[2], cap.lastEdges[3]);
            if (in.ms >= cap.changeSayMs + kSkySayEveryMs) say = t, cap.changeSayMs = in.ms;
        }
    }
    if (cap.alternating && (cap.changeMs.empty() || in.ms > cap.changeMs.back() + kChangeWindowMs))
        cap.alternating = false;  // (settled: the next episode said again)
    bool refused = false;
    if (cap.alternating) {
        refused = true;
        why = "the sky's grid changes back and forth: the game's own sky until it settles";
    } else if (cap.changeHold > 0) {
        --cap.changeHold, hold = true;
    }
    std::copy(std::begin(in.edges), std::end(in.edges), std::begin(cap.lastEdges));
    cap.lastChosen = in.chosen, cap.haveLast = true;
    return refused;
}
}  // namespace

namespace {
fog_native::Candidate fog_view(const SourceAt& range, uint32_t ix, DescRecord& v) {
    if (ix >= 131072 || !view_at(range, ix, v) || !v.resource || v.dim != D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
        v.format != DXGI_FORMAT_R16G16B16A16_FLOAT || !is_followed(v.resource))
        return {};
    return {reinterpret_cast<uintptr_t>(v.resource), ix, made_age(v.resource), slot_stamp(range, ix)};
}
bool fog_current(const FogPair& pair) {
    if (!pair.frame || !volume_rule_asked() || !skyOwn.load(std::memory_order_relaxed)) return false;
    DescRecord resolvedViews[2]{};
    for (int i = 0; i < 2; ++i) {
        if (!fog_native::same(pair.eye[i], fog_view(pair.range, pair.eye[i].index, resolvedViews[i]))) return false;
        if (is_placed(resolvedViews[i].resource) && placedDrops.load(std::memory_order_relaxed) >= 2) return false;
    }
    return made_like(resolvedViews[0], resolvedViews[1]);
}
// One upload page holds a gate and three full CBVs per recording. Private readback
// pairs never cross recordings until the prior submit is known to have completed.
constexpr UINT kLaneCount = 64, kLaneBytes = 4 * kCbvBytes, kCaptureCount = 16;
constexpr uint64_t kRowBudget = (1 + 2 * kCaptureCount) * 65536ull;
static_assert(kLaneCount * kLaneBytes == 65536);
std::mutex recordLock;
std::atomic<uint64_t> liveToken[kLaneCount]{};
uint64_t nextToken = 0;
struct FogRecord {
    fog_ticket::Lane life;
    uint64_t token = 0, lastSample = 0, serial = 0;
    UINT slot = UINT_MAX, capture = UINT_MAX;
    bool writer = false, replay = false;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<List> before, after;
    FogPair output;
    uint64_t completed() const { return fence ? fence->GetCompletedValue() : 0; }
    bool released(UINT i) {
        if (liveToken[i].load() != token) life.list = nullptr;
        return life.reusable(completed());
    }
};
struct FogCapture {
    ComPtr<ID3D12Resource> buffer, readback;
    const uint8_t* mapped = nullptr;
};
struct FogArena {
    // cap releases its own references on a device change. A closed capture can outlive it.
    ComPtr<ID3D12RootSignature> captureRoot;
    ComPtr<ID3D12PipelineState> capturePso;
    ComPtr<ID3D12Resource> rows;
    uint8_t* mapped = nullptr;
    FogRecord records[kLaneCount];
    FogCapture captures[kCaptureCount];
    uint8_t snapshot[kFrames][3 * kCbvBytes]{};
    uint32_t captured[kFrames]{};
    bool create(ID3D12Device* d) {
        D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 65536,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
        D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD}, local{D3D12_HEAP_TYPE_DEFAULT},
            down{D3D12_HEAP_TYPE_READBACK};
        if (FAILED(d->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&rows))) ||
            !rows->GetGPUVirtualAddress() || FAILED(rows->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) ||
            !mapped)
            return false;
        for (auto& c : captures) {
            void* ptr = nullptr;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(d->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &desc,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                  IID_PPV_ARGS(&c.buffer))) ||
                !c.buffer->GetGPUVirtualAddress())
                return false;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            if (FAILED(d->CreateCommittedResource(&down, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&c.readback))) ||
                FAILED(c.readback->Map(0, nullptr, &ptr)) || !ptr)
                return false;
            c.mapped = static_cast<const uint8_t*>(ptr);
        }
        return true;
    }
};
FogArena arena;
bool fog_setup() {
    if (flow.ready.load(std::memory_order_acquire)) return !flow.stopped.load();
    std::lock_guard<std::mutex> lock(recordLock);
    if (flow.stopped.load() || !device) return false;
    if (flow.ready.load()) return true;
    Own own;
    auto* d = device.Get();
    DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
    if (!memory_info(d, mi) || mi.Budget <= mi.CurrentUsage ||
        mi.Budget - mi.CurrentUsage < kRowBudget + (128ull << 20) || !vram_room_for(d, kRowBudget, kVramProbe))
        return false;
    if (!arena.create(d)) {
        vram_alive(nullptr, kVramProbe, kRowBudget);
        arena = {};
        flow.stopped.store(true);
        log_line("d3d12 multiview: stereo volume declined private capture allocation");
        return false;
    }
    arena.captureRoot = cap.root;
    arena.capturePso = cap.pso;
    vram_alive(arena.rows.Get(), kVramProbe, kRowBudget);
    flow.ready.store(true, std::memory_order_release);
    return true;
}
// recordLock held. The private-data release callback only changes an atomic token.
// Replacing an older sentinel during Reset cannot retire a newer recording.
FogRecord* fog_recording(List* l, ListState& s, uint64_t f, bool sample = false) {
    if (!s.recordGen || !arena.rows || flow.stopped.load()) return nullptr;
    bool used[kCaptureCount]{};
    UINT available = UINT_MAX;
    if (s.fogLane == UINT_MAX || sample) {
        for (UINT i = 0; i < kLaneCount; ++i) {
            auto& rec = arena.records[i];
            if (rec.released(i) && (!rec.lastSample || f > rec.lastSample + kSkyLag)) {
                rec.capture = UINT_MAX;
                if (available == UINT_MAX) available = i;
            }
            if (rec.capture < kCaptureCount) used[rec.capture] = true;
        }
    }
    if (s.fogLane == UINT_MAX) {
        if (available == UINT_MAX) return nullptr;
        auto& rec = arena.records[available];
        Own own;
        if (!rec.fence && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&rec.fence))))
            return nullptr;
        const uint64_t token = (++nextToken) * kLaneCount + available;
        liveToken[available].store(token);
        if (!attach_sentinel(l, kKindFogList, token)) return nullptr;
        rec.token = token;
        rec.life = {l, s.recordGen, 0, {}};
        rec.slot = UINT_MAX;
        rec.lastSample = 0;
        rec.writer = rec.replay = false;
        rec.before.Reset();
        rec.after.Reset();
        rec.allocator.Reset();
        std::memset(arena.mapped + available * kLaneBytes, 0, kLaneBytes);
        s.fogLane = available;
        s.fogParticipant = true;
    }
    if (s.fogLane >= kLaneCount) return nullptr;
    auto& rec = arena.records[s.fogLane];
    if (!rec.life.matches(l, s.recordGen) || rec.life.ticket.sealed || liveToken[s.fogLane].load() != rec.token)
        return nullptr;
    if (sample) {
        if (rec.lastSample && rec.lastSample != f) return nullptr;
        if (rec.capture == UINT_MAX) {
            for (UINT i = 0; i < kCaptureCount; ++i)
                if (!used[i]) {
                    rec.capture = i;
                    break;
                }
            if (rec.capture == UINT_MAX) return nullptr;
        }
        rec.lastSample = f;
    }
    return &rec;
}
// The two quality layouts share one physical allocation.
// Four descriptors are carved out of the layer's existing tail before the ring is initialized.
struct FogMirror {
    std::mutex lock;
    std::vector<uint8_t> bytes;
    ComPtr<ID3D12Heap> memory;
    ComPtr<ID3D12DescriptorHeap> clearHeap;
    ComPtr<ID3D12Resource> grid[2];
    struct Twin {
        ID3D12RootSignature* root;
        UINT out, depth;
        ComPtr<ID3D12PipelineState> pso;
    };
    std::vector<Twin> twins;
    uint64_t heapGen = 0, frame = 0, gen = 0;
    List* writer = nullptr;
    UINT seen = 0, born = 0;
    bool wrote = false, disabled = false;
    unsigned misses = 0;
};
FogMirror fm;
fog_ticket::Proof current_scatter() {
    std::lock_guard<std::mutex> guard(fm.lock);
    return {fm.writer,  fm.frame, fm.gen,
            fm.heapGen, fm.born,  !fm.disabled && fm.wrote && fm.seen == 2 && fm.writer && fm.gen};
}
bool fog_layout(UINT width, UINT height, UINT& mode) {
    if (width == 144 && height == 81) {
        mode = 0;
        return true;
    }
    if (width == 192 && height == 108) {
        mode = 1;
        return true;
    }
    return false;
}
bool fog_bound(const ListState& s, const HeapRec& heap) {
    for (UINT i = 0; i < s.heapN && i < 2; ++i)
        if (s.heaps[i] == heap.heap) return true;
    return false;
}
bool fog_space(const TableShape& t, bool uav, uint32_t space) {
    for (const auto& r : uav ? t.uavRanges : t.srvRanges)
        if (r.space == space && !r.base && !r.offset && (r.count == UINT_MAX || r.count == 131072)) return true;
    return false;
}
bool mirror_make(const HeapRec& heap) {
    if (fm.memory) return fm.heapGen == heap.generation && fm.grid[0] && fm.grid[1];
    if (heap.count != 999424 || heap.ring.size != 476 || !heap.generation || heap.tail != 576 ||
        heap.cullAt != 999904 || heap.maskAt != 999936 || !heap.visible)
        return false;
    auto d = device.Get();
    if (!d || !uavOriginal || !srvOriginal) return false;
    D3D12_RESOURCE_DESC desc[2]{};
    uint64_t need = 0;
    for (unsigned i = 0; i < 2; i++) {
        desc[i] = {D3D12_RESOURCE_DIMENSION_TEXTURE3D,
                   0,
                   i ? 192ull : 144ull,
                   i ? 108u : 81u,
                   UINT16(i ? 160 : 128),
                   1,
                   DXGI_FORMAT_R16G16B16A16_FLOAT,
                   {1, 0},
                   D3D12_TEXTURE_LAYOUT_UNKNOWN,
                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        auto info = d->GetResourceAllocationInfo(0, 1, &desc[i]);
        if (!info.SizeInBytes || info.SizeInBytes > 30ull * 1024 * 1024 || info.Alignment > 65536) return false;
        need = std::max(need, uint64_t(info.SizeInBytes));
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
    if (need + kRowBudget > (30ull << 20) || !memory_info(d, mi) || mi.Budget <= mi.CurrentUsage ||
        mi.Budget - mi.CurrentUsage < need + (128ull << 20))
        return false;
    Own own;
    D3D12_DESCRIPTOR_HEAP_DESC cpuDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    if (FAILED(d->CreateDescriptorHeap(&cpuDesc, IID_PPV_ARGS(&fm.clearHeap)))) return false;
    if (!vram_room_for(d, need, kVramProbe)) return false;
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = need;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    ComPtr<ID3D12Heap> storage;
    ComPtr<ID3D12Resource> r[2];
    if (FAILED(d->CreateHeap(&hd, IID_PPV_ARGS(&storage)))) {
        vram_alive(nullptr, kVramProbe, need);
        return false;
    }
    for (unsigned i = 0; i < 2; i++) {
        if (FAILED(d->CreatePlacedResource(storage.Get(), 0, &desc[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                           nullptr, IID_PPV_ARGS(&r[i])))) {
            vram_alive(nullptr, kVramProbe, need);
            return false;
        }
    }
    vram_alive(r[0].Get(), kVramProbe, need);
    for (unsigned i = 0; i < 2; i++) {
        auto cpu = [&](unsigned off) {
            return D3D12_CPU_DESCRIPTOR_HANDLE{heap.cpu + SIZE_T(fogTail + 2 * i + off) * heap.step};
        };
        uavOriginal(d, r[i].Get(), nullptr, nullptr, cpu(0));
        uavOriginal(d, r[i].Get(), nullptr, nullptr,
                    {fm.clearHeap->GetCPUDescriptorHandleForHeapStart().ptr + i * heap.step});
        srvOriginal(d, r[i].Get(), nullptr, cpu(1));
        fm.grid[i] = r[i];
    }
    fm.memory = storage;
    fm.heapGen = heap.generation;
    logf("d3d12 multiview: stereo volume private heap bytes=%llu heap=%llu tail=%u", need, fm.heapGen, fogTail);
    return true;
}
bool mirror_failure(const char* why) {
    if (fm.misses++ < 8 || fm.misses % 600 == 0)
        logf("d3d12 multiview: stereo volume declined %s frame=%llu", why, fm.frame);
    return false;
}
bool mirror_ready(const ListState& s, const FogPair& pair, uint64_t f) {
    if (!fog_current(pair) || f > pair.frame + 150) return false;
    auto shape = shape_of(s.gfxRoot);
    if (!fog_tail::certified(s.gfxRoot, false) || pair.range.param != 8 || !shape || pair.range.param < 0 ||
        size_t(pair.range.param) >= shape->params.size() || !fog_space(shape->params[pair.range.param], false, 2) ||
        s.gfxTables[pair.range.param] != pair.range.table)
        return false;
    UINT base = 0;
    auto heap = heap_at_gpu(pair.range.table, base);
    if (!heap || base != fogBase || !fog_bound(s, *heap)) return false;
    return true;
}

}  // namespace

void fog_snapshot(uint32_t slot, unsigned row, const float* data) {
    if (slot >= kFrames || row >= 3) return;
    std::lock_guard<std::mutex> guard(cap.lock);
    if (!proposed[slot].frame) return;
    std::memcpy(arena.snapshot[slot] + row * kCbvBytes, data, kCbvBytes);
    arena.captured[slot] |= 1u << row;
}

void fog_disposed(uint64_t token) {
    liveToken[token % kLaneCount].compare_exchange_strong(token, 0);
}
void fog_reset(List* list, const ListState& s) {
    if (s.fogLane >= kLaneCount) return;
    std::lock_guard<std::mutex> lock(recordLock);
    arena.records[s.fogLane].life.reset(list, s.recordGen);
}

D3D12_GPU_VIRTUAL_ADDRESS fog_rows(List* l, ListState& s) {
    const UINT slot = s.focusSlot;
    if (!volume_rule_asked() || !s.stereo || !s.recordGen || slot >= kFrames ||
        l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || flow.stopped.load() || !flow.ready.load())
        return 0;
    const uint64_t f = frames.load() + 1;
    std::lock_guard<std::mutex> guard(cap.lock);
    const auto& ticket = proposed[slot];
    if (ticket.frame != f || arena.captured[slot] != 7 || !mirror_ready(s, fogSlots[slot], f)) return 0;
    std::lock_guard<std::mutex> lock(recordLock);
    auto* rec = fog_recording(l, s, f);
    if (!rec || rec->writer) return 0;
    if (rec->slot == UINT_MAX) {
        rec->slot = slot;
        rec->life.ticket = ticket;
        uint8_t* dest = arena.mapped + s.fogLane * kLaneBytes;
        std::memcpy(dest, arena.snapshot[slot], 3 * kCbvBytes);
        uint32_t nativeRows[16];
        fog_ticket::private_sky(nativeRows, fogSlots[slot].eye[0].index);
        for (UINT row = 0; row < 3; ++row)
            std::memcpy(dest + row * kCbvBytes + dxil::kSkyRow * 16, nativeRows, sizeof(nativeRows));
    }
    if (rec->slot != slot || rec->life.ticket.frame != f) return 0;
    return arena.rows->GetGPUVirtualAddress() + s.fogLane * kLaneBytes;
}

static bool writer_current(const FogRecord& rec, const fog_ticket::Proof& proof, uint64_t frame) {
    const auto& pair = rec.output;
    UINT mode = 0, base = 0;
    const auto heap = heap_at_gpu(pair.range.table, base);
    if (!learned.frame || learned.range.table != pair.range.table || learned.output != pair.output ||
        !fog_native::same(learned.eye[0], pair.eye[0]) || !fog_native::same(learned.eye[1], pair.eye[1]) || !heap ||
        base != fogBase || heap->generation != proof.heap || !fog_layout(pair.width, pair.height, mode) ||
        rec.life.ticket.index != fogTail + 2 * mode + 1 - fogBase || frame > pair.frame + 150 || !fog_current(pair) ||
        !rec.life.matches(proof.list, proof.gen) || !rec.life.ticket.eligible(proof, frame, true, true, true, true))
        return false;
    DescRecord view{};
    return census_descriptor(heap->gpu + uint64_t(fogUBase + pair.output) * heap->step, view) && view.kind == 2 &&
           reinterpret_cast<uintptr_t>(view.resource) == pair.eye[1].resource &&
           made_age(view.resource) == pair.eye[1].born && view.w == pair.width && view.h == pair.height &&
           view.dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
}

// Direct command lists can be submitted again only after their previous execution has finished.
// Refresh both gates on every submission, including foreign queues and replays. Only the owner
// can insert the lists touching the aliased storage, immediately around its one eligible writer.
void fog_execute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds,
                 const std::function<void(UINT, ID3D12CommandList* const*, UINT)>& forward) {
    if (!flow.ready.load(std::memory_order_acquire)) return forward(n, cmds, UINT_MAX);
    bool participates = false;
    for (UINT i = 0; i < n; ++i)
        if (state_of(reinterpret_cast<List*>(cmds[i])).fogParticipant) {
            participates = true;
            break;
        }
    if (!participates) return forward(n, cmds, UINT_MAX);
    std::lock_guard<std::mutex> ordered(flow.submit);
    const uint64_t frame = frames.load() + 1;
    const bool direct = q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT;
    UINT pos[kLaneCount]{}, count[kLaneCount]{};
    uint64_t gen[kLaneCount]{};
    UINT writes = 0, writerAt = UINT_MAX;
    std::unique_ptr<ID3D12CommandList*[]> batch;
    bool enabled = false, held = false;
    {
        std::lock_guard<std::mutex> guard(cap.lock);
        const auto proof = current_scatter();
        std::lock_guard<std::mutex> lock(recordLock);
        for (UINT i = 0; i < n; ++i) {
            const auto& st = state_of(reinterpret_cast<List*>(cmds[i]));
            if (!st.fogParticipant) continue;
            for (UINT k = 0; k < kLaneCount; ++k) {
                auto& rec = arena.records[k];
                if (rec.life.list != cmds[i] || liveToken[k].load() != rec.token) continue;
                if (rec.writer) ++writes;
                ++count[k];
                pos[k] = i;
                gen[k] = st.fogLane == k ? st.recordGen : 0;
            }
        }
        if (writes) flow.writerFrame = 0;
        for (UINT k = 0; k < kLaneCount; ++k) {
            auto& rec = arena.records[k];
            if (!count[k] || !rec.writer) continue;
            const UINT at = pos[k];
            float gate = 0;
            if (fog_ticket::owner_allows(flow.owner.Get(), q, direct, !rec.life.ticket.sealed, writes == 1,
                                         !flow.stopped.load() && n <= 4096 && rec.life.matches(cmds[at], gen[k])) &&
                writer_current(rec, proof, frame)) {
                batch.reset(new (std::nothrow) ID3D12CommandList*[n + 2]);
                if (batch) {
                    std::copy_n(cmds, at, batch.get());
                    batch[at] = rec.before.Get();
                    batch[at + 1] = cmds[at];
                    batch[at + 2] = rec.after.Get();
                    std::copy_n(cmds + at + 1, n - at - 1, batch.get() + at + 3);
                    if (!flow.owner) flow.owner = q;
                    flow.writer = cmds[at];
                    flow.writerGeneration = gen[k];
                    flow.writerFrame = frame;
                    flow.writerIndex = rec.life.ticket.index;
                    flow.writerQueue = q;
                    writerAt = at;
                    gate = 1;
                }
            }
            std::memcpy(arena.mapped + k * kLaneBytes + 3 * kCbvBytes, &gate, sizeof(gate));
        }
        for (UINT k = 0; k < kLaneCount; ++k) {
            if (!count[k]) continue;
            auto& rec = arena.records[k];
            auto& life = rec.life;
            rec.replay = life.ticket.sealed || count[k] > 1 || !life.matches(cmds[pos[k]], gen[k]);
            life.until = UINT64_MAX;
            if (rec.slot < kFrames) {
                const UINT slot = rec.slot;
                const auto& ticket = life.ticket;
                UINT base = 0;
                const auto heap = heap_at_gpu(fogSlots[slot].range.table, base);
                const bool fresh = !flow.stopped.load() && proposed[slot].frame == frame &&
                                   flow.writerIndex == ticket.index && proposed[slot].index == ticket.index &&
                                   proposed[slot].born == ticket.born && heap && heap->generation == ticket.heap &&
                                   base == fogBase && fog_current(fogSlots[slot]);
                const bool earlier =
                    (!writes || writerAt < pos[k]) && proof.precedes(cmds[pos[k]], q, flow.writer, flow.writerQueue,
                                                                     flow.writerFrame, flow.writerGeneration);
                const bool ok = ticket.eligible(proof, frame, direct, earlier, !rec.replay, fresh);
                const uint32_t index =
                    life.prepare(cmds[pos[k]], gen[k], ok) == fog_ticket::Copy::Enable ? ticket.index : 0;
                for (UINT row = 0; row < 3; ++row)
                    std::memcpy(arena.mapped + k * kLaneBytes + row * kCbvBytes + dxil::kSkyRow * 16 + 8, &index, 4);
                if (index)
                    enabled = true;
                else
                    held = true;
            }
            life.ticket.sealed = true;
        }
    }
    std::atomic_thread_fence(std::memory_order_release);
    if (batch)
        forward(n + 2, batch.get(), writerAt);
    else
        forward(n, cmds, UINT_MAX);
    static std::atomic<bool> loggedEnable{false}, loggedHeld{false};
    if (enabled && !loggedEnable.exchange(true))
        log_line("d3d12 multiview: stereo volume enabled for ordered private readers");
    if (held && !loggedHeld.exchange(true))
        log_line("d3d12 multiview: stereo volume original rows, reader proof incomplete");
    for (UINT k = 0; k < kLaneCount; ++k)
        if (count[k]) {
            auto& rec = arena.records[k];
            const uint64_t done = ++rec.serial;
            const bool signalled = SUCCEEDED(q->Signal(rec.fence.Get(), done));
            std::lock_guard<std::mutex> lock(recordLock);
            if (signalled && !flow.stopped.load())
                rec.life.until = done;
            else if (!flow.stopped.exchange(true))
                log_line("d3d12 multiview: stereo volume stopped, submission signal failed");
        }
}

void mirror_note(const D3D12_SHADER_BYTECODE& cs) {
    if (!cs.pShaderBytecode || cs.BytecodeLength != 4600 || !volume_rule_asked()) return;
    const auto* ptr = static_cast<const uint8_t*>(cs.pShaderBytecode);
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < cs.BytecodeLength; i++) hash = (hash ^ ptr[i]) * 1099511628211ull;
    if (hash != 0x5698b674822de8bdull) return;
    std::lock_guard<std::mutex> guard(fm.lock);
    if (fm.bytes.empty()) fm.bytes.assign(ptr, ptr + cs.BytecodeLength);
}
bool mirror_scatter(List* l, ListState& s, UINT x, UINT y, UINT z) {
    if (!volume_rule_asked() || flow.stopped.load() || !flow.ready.load(std::memory_order_acquire) ||
        !computePsoOriginal || !barrierOriginal || !psoOriginal || z != 1 || (x != 18 && x != 24) ||
        pso_hashes(s.gamePso).first != 0x5698b674822de8bdull)
        return false;
    const auto f = frames.load() + 1;
    FogPair pair;
    {
        std::lock_guard<std::mutex> guard(cap.lock);
        pair = learned;
    }
    if (!fog_current(pair) || f > pair.frame + 150 || s.renderPass || !s.computeRoot || !s.recordGen ||
        l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return false;
    UINT base = 0;
    auto heap = heap_at_gpu(pair.range.table, base);
    auto shape = shape_of(s.computeRoot);
    std::lock_guard<std::mutex> guard(fm.lock);
    if (fm.disabled) return false;
    if (fm.frame != f) {
        fm.frame = f;
        fm.seen = 0;
        fm.wrote = false;
        fm.writer = l;
        fm.gen = s.recordGen;
        fm.born = pair.eye[1].born;
    }
    ++fm.seen;
    if (fm.seen == 1) return false;
    if (fm.seen != 2 || fm.writer != l || fm.gen != s.recordGen || fm.born != pair.eye[1].born)
        return mirror_failure("pair");
    if (!fog_tail::certified(s.computeRoot, true) || !heap || base != fogBase || !fog_bound(s, *heap) || !shape ||
        shape->params.size() != 3 || !fog_space(shape->params[2], true, 20) || !fog_space(shape->params[1], false, 2) ||
        s.computeTables[1] != pair.range.table || s.computeTables[2] != heap->gpu + uint64_t(fogUBase) * heap->step)
        return mirror_failure("tables");
    UINT mode = 0;
    if (!fog_layout(pair.width, pair.height, mode) || x != (mode ? 24u : 18u) || y != (mode ? 14u : 11u) ||
        pair.output <= 1 || pair.output >= 131072)
        return mirror_failure("size");
    DescRecord view{};
    if (!census_descriptor(s.computeTables[2] + uint64_t(pair.output) * heap->step, view) || view.kind != 2 ||
        reinterpret_cast<uintptr_t>(view.resource) != pair.eye[1].resource ||
        made_age(view.resource) != pair.eye[1].born || view.w != pair.width || view.h != pair.height ||
        view.dim != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        return mirror_failure("UAV");
    if (fm.bytes.empty()) return mirror_failure("no bytecode");
    if (!mirror_make(*heap)) {
        fm.disabled = true;
        return mirror_failure("allocation");
    }
    const UINT depth = mode ? 160 : 128;
    ID3D12PipelineState* twin = nullptr;
    for (auto& t : fm.twins)
        if (t.root == s.computeRoot && t.out == pair.output && t.depth == depth) twin = t.pso.Get();
    Own own;
    if (!twin) {
        if (fm.twins.size() >= 8) {
            fm.disabled = true;
            return mirror_failure("PSO cap");
        }
        std::string error;
        auto code = dxil::fog_mirror_cs(fm.bytes.data(), fm.bytes.size(), pair.output, fogTail + 2 * mode - fogUBase,
                                        depth, opts.reg, opts.space, error);
        if (code.empty()) {
            fm.disabled = true;
            logf("d3d12 multiview: stereo volume assemble %s", error.c_str());
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = s.computeRoot;
        pd.CS = {code.data(), code.size()};
        ComPtr<ID3D12PipelineState> made;
        auto hr = computePsoOriginal(device.Get(), &pd, IID_PPV_ARGS(&made));
        if (FAILED(hr) || !made) {
            fm.disabled = true;
            logf("d3d12 multiview: stereo volume PSO %08x", unsigned(hr));
            return false;
        }
        twin = made.Get();
        fm.twins.push_back({s.computeRoot, pair.output, depth, made});
        logf("d3d12 multiview: stereo volume ready PSO output=%u depth=%u born=%u", pair.output, depth, fm.born);
    }
    uint32_t param = 0;
    if (!root_index(s.computeRoot, param) || param != 3) return mirror_failure("missing gate");
    std::lock_guard<std::mutex> lock(recordLock);
    auto* rec = fog_recording(l, s, f);
    if (!rec || rec->slot != UINT_MAX || rec->writer) return mirror_failure("recording");
    auto* d = device.Get();
    if (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&rec->allocator))) ||
        FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, rec->allocator.Get(), nullptr,
                                    IID_PPV_ARGS(&rec->before))))
        return mirror_failure("writer setup");
    auto* before = rec->before.Get();
    ID3D12DescriptorHeap* bound[] = {heap->heap};
    before->SetDescriptorHeaps(1, bound);
    auto r = fm.grid[mode].Get();
    D3D12_RESOURCE_BARRIER rb[2]{};
    rb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    rb[0].Aliasing = {nullptr, r};
    rb[1].Transition = {r, 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    before->ResourceBarrier(2, rb);
    // The reader probes one texel for a successful scatter before redirecting the sample.
    const FLOAT unwritten[4] = {0, 0, 0, -1};
    before->ClearUnorderedAccessViewFloat({heap->gpu + uint64_t(fogTail + 2 * mode) * heap->step},
                                          {fm.clearHeap->GetCPUDescriptorHandleForHeapStart().ptr + mode * heap->step},
                                          r, unwritten, 0, nullptr);
    D3D12_RESOURCE_BARRIER uav{};
    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav.UAV.pResource = r;
    before->ResourceBarrier(1, &uav);
    if (FAILED(before->Close()) || FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, rec->allocator.Get(),
                                                               nullptr, IID_PPV_ARGS(&rec->after))))
        return mirror_failure("writer clear");
    std::swap(rb[1].Transition.StateBefore, rb[1].Transition.StateAfter);
    rec->after->ResourceBarrier(1, &rb[1]);
    if (FAILED(rec->after->Close())) return mirror_failure("writer close");
    rec->life.ticket = {f, heap->generation, pair.eye[1].born, fogTail + 2 * mode + 1 - fogBase};
    rec->writer = true;
    rec->output = pair;
    // The game list only writes the grid when its submission turns on the gate.
    l->SetComputeRootConstantBufferView(param,
                                        arena.rows->GetGPUVirtualAddress() + s.fogLane * kLaneBytes + 3 * kCbvBytes);
    psoOriginal(l, twin);
    dispatchOriginal(l, x, y, z);
    psoOriginal(l, s.gamePso);
    fm.wrote = true;
    return true;
}

struct FogSample {
    uint64_t token = 0;
    uint32_t epoch = 0;
    uint64_t f = 0, hash = 0;
    UINT n = 0, kind = 0;
    UINT64 tables[16] = {};
    std::shared_ptr<const RootShape> shape;
    uint64_t va = 0;
};
constexpr UINT fogN = 16, fogStride = 288;
static_assert(fogN * fogStride <= 65536);
static FogSample fogSamples[kSkySlots][fogN];
static std::mutex fogLock;
void fog_observe(List* l, ListState& s, bool cs) {
    const auto f = frames.load(std::memory_order_relaxed) + 1;
    if (!volume_rule_asked() || !skyOwn.load(std::memory_order_relaxed)) return;
    if (f % 48 >= 3 || flow.stopped.load() || s.renderPass || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        (!cs && !s.stereo && !s.roomTargets))
        return;
    const auto hashes = pso_hashes(s.gamePso);
    const auto h = cs ? hashes.first : hashes.second;
    const UINT kind = cs ? (h == 0x2411962e4e2588fbULL   ? 1
                            : h == 0x5698b674822de8bdULL ? 2
                                                         : 0)
                         : (s.stereo ? (fog_native::taps(h) ? 3 : 0) : (fog_native::observeEye(h) ? 4 : 0));
    if (!kind) return;
    const int inj[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 24, 25, 26};
    const int sc[] = {0, 1};
    const int dr[] = {90, 98};
    const int* which = kind == 1 ? inj : kind == 2 ? sc : dr;
    const UINT n = kind == 1 ? 15 : 2;
    const char* why = nullptr;
    const auto va = root_cbv(l, s, cs, 0, cs ? 0 : 1, which, n, why, D3D12_SHADER_VISIBILITY_PIXEL);
    if (!va) return;
    auto root = cs ? s.computeRoot : s.gfxRoot;
    auto shape = shape_of(root);
    if (!shape || !cap_setup() || !fog_setup()) return;
    const UINT slot = static_cast<UINT>(f % kSkySlots);
    // Surface readers may consume a validated pair but never establish one.
    if (kind == 3 && fog_native::surface(h)) return;
    FogCapture* capture = nullptr;
    UINT pos = (kind - 1) * 4;
    {
        std::lock_guard<std::mutex> guard(fogLock);
        while (pos < kind * 4 && fogSamples[slot][pos].f == f) {
            if (!cs && fogSamples[slot][pos].va == va && fogSamples[slot][pos].hash == h) return;
            ++pos;
        }
        if (pos >= kind * 4 || (kind == 3 && pos == 11)) return;
        std::lock_guard<std::mutex> lock(recordLock);
        auto* rec = fog_recording(l, s, f, true);
        if (!rec) return;
        capture = &arena.captures[rec->capture];
        auto& a = fogSamples[slot][pos];
        a.token = rec->token;
        a.epoch = view_age_tick();
        a.f = f;
        a.hash = h;
        a.n = n;
        a.kind = kind;
        a.va = va;
        a.shape = shape;
        for (UINT i = 0; i < 16; i++) a.tables[i] = cs ? s.computeTables[i] : s.gfxTables[i];
    }
    copy_rows(l, s, va, which, n, 0, fogStride * pos, f, capture->buffer.Get(), capture->readback.Get());
}

namespace {
ID3D12Resource* fog_resource(const FogSample& a, bool uav, uint32_t ix) {
    if (!a.shape || ix >= 131072) return nullptr;
    for (size_t i = 0; i < a.shape->params.size() && i < 16; ++i) {
        const auto& t = a.shape->params[i];
        if (!a.tables[i]) continue;
        for (const auto& r : uav ? t.uavRanges : t.srvRanges) {
            if (r.space != (uav ? 20u : 2u) || ix < r.base || ix - r.base >= r.count) continue;
            const auto gpu = a.tables[i] + (uint64_t(r.offset) + ix - r.base) * viewStep.load();
            DescRecord d{};
            if (!census_descriptor(gpu, d) || d.kind != (uav ? 2 : 1) || d.dim != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                return nullptr;
            return d.resource;
        }
    }
    return nullptr;
}
void fog_learn(uint64_t now) {
    if (!volume_rule_asked() || now <= kSkyLag) return;
    const uint64_t f = now - kSkyLag;
    if (f % 48 >= 3) return;
    const UINT slot = static_cast<UINT>(f % kSkySlots);
    fog_native::Producer p[2]{};
    uintptr_t inputs[2] = {}, outputs[2] = {};
    UINT ni = 0, ns = 0;
    FogPair next{};
    uint32_t sampled = UINT32_MAX;
    float width = 0, height = 0;
    for (UINT k = 0; k < fogN; k++) {
        FogSample a;
        {
            std::lock_guard<std::mutex> guard(fogLock);
            a = fogSamples[slot][k];
        }
        if (a.f != f || !a.shape) continue;
        sampled = std::min(sampled, a.epoch);
        uint8_t data[fogStride];
        {
            std::lock_guard<std::mutex> lock(recordLock);
            const auto& rec = arena.records[a.token % kLaneCount];
            if (!a.token || rec.token != a.token || rec.lastSample != f || rec.capture >= kCaptureCount ||
                !fog_ticket::readable(rec.life.until, rec.completed(), rec.replay))
                return;
            std::memcpy(data, arena.captures[rec.capture].mapped + fogStride * k, (a.n + 1) * 16);
        }
        if (!stamped(data + a.n * 16, f)) return;
        uint32_t v[60] = {};
        float u[60] = {};
        std::memcpy(v, data, a.n * 16);
        std::memcpy(u, v, a.n * 16);
        if (!stamped(data + a.n * 16, f)) return;

        if (a.kind == 1) {
            if (ni == 2) return;
            auto& e = p[ni++];
            for (int i = 0; i < 3; ++i) e.center += u[i * 4 + 2] * u[16 + i * 4];
            e.injected = reinterpret_cast<uintptr_t>(fog_resource(a, true, v[55]));
        } else if (a.kind == 2) {
            if (ns == 2) return;
            inputs[ns] = reinterpret_cast<uintptr_t>(fog_resource(a, false, v[5]));
            if (ns == 1) next.output = v[4];
            outputs[ns++] = reinterpret_cast<uintptr_t>(fog_resource(a, true, v[4]));
        } else {
            if (!(u[6] > 0 && u[7] > 0 && u[5] == 0)) return;
            if (width != 0 && (u[6] != width || u[7] != height)) return;
            width = u[6];
            height = u[7];
            const int eye = a.kind == 3 ? 0 : 1;
            if (!eye && u[4] != 0) return;
            if (eye && u[4] != width) continue;
            SourceAt range{};
            for (size_t i = 0; i < a.shape->params.size() && i < 16; ++i) {
                uint32_t off = 0;
                if (a.tables[i] && srv_descriptor(a.shape->params[i], 2, 0, off) && off == 0) {
                    range.bindless = true;
                    range.shape = a.shape;
                    range.param = static_cast<int>(i);
                    range.rangeSpace = 2;
                    range.table = a.tables[i];
                    break;
                }
            }
            if (!range.table || (next.range.table && next.range.table != range.table)) return;
            if (!eye) next.range = range;
            DescRecord d{};
            auto c = fog_view(range, v[3], d);
            if (!c.resource || (next.eye[eye].resource && !fog_native::same(c, next.eye[eye]))) return;
            next.eye[eye] = c;
            if (eye) {
                next.width = d.w;
                next.height = d.h;
            }
        }
    }
    if (ni != 2 || ns != 2 || inputs[0] == inputs[1]) return;
    for (auto& e : p)
        for (int j = 0; j < 2; ++j)
            if (inputs[j] == e.injected) {
                e.integrated = inputs[j];
                e.output = outputs[j];
            }
    if (!fog_native::match(p, next.eye[0], next.eye[1], sampled)) return;
    if (outputs[1] != next.eye[1].resource) return;
    next.frame = f;
    std::lock_guard<std::mutex> guard(cap.lock);
    if (!fog_current(next)) {
        return;
    }
    const bool changed = !learned.frame || learned.range.table != next.range.table ||
                         !fog_native::same(learned.eye[0], next.eye[0]) ||
                         !fog_native::same(learned.eye[1], next.eye[1]);
    if (changed) {
        rowsGen.fetch_add(1);
        fog_clear();
    }
    for (int e = 0; e < 2; ++e) {
        auto* r = reinterpret_cast<ID3D12Resource*>(next.eye[e].resource);
        pairTex[8 + e].store(r);
        watch_add(r);
    }
    if (!fog_current(next)) {
        fog_clear();
        return;
    }
    learned = next;
    if (changed) logf("d3d12 multiview: native fog: learned SPS grid %u -> %u", next.eye[0].index, next.eye[1].index);
}
}  // namespace

void fog_publish(uint32_t slot, float (&h)[2][8]) {
    if (!volume_rule_asked() || flow.stopped.load() || slot >= kFrames) return;
    std::lock_guard<std::mutex> guard(cap.lock);
    fogSlots[slot] = {};
    proposed[slot] = {};
    arena.captured[slot] = 0;
    if (!learned.frame) {
        return;
    }
    const bool current = fog_current(learned);
    if (!current || frames.load() + 1 > learned.frame + 150) {
        fog_clear();
        return;
    }
    if (h[0][0] != 0 || h[1][0] != 0) {
        return;
    }
    UINT mode = 0;
    if (!fog_layout(learned.width, learned.height, mode)) return;
    const uint32_t privateIndex = fogTail + 2 * mode + 1 - fogBase;
    {
        std::lock_guard<std::mutex> publishGuard(fm.lock);
        if (!fm.memory || fm.disabled) return;
        proposed[slot] = {frames.load(std::memory_order_relaxed) + 1, fm.heapGen, learned.eye[1].born, privateIndex};
    }
    fogSlots[slot] = learned;
}

void sky_eye_frame() {
    if (!cap.ready.load(std::memory_order_acquire) || !cap.mapped) return;
    const uint64_t now = frames.load(std::memory_order_relaxed) + 1;
    fog_learn(now);
    std::string say, rows, fog, verdicts, noRead, gridsSay, switchSay, hazeSay, chainSay, readsSay,
        ownSay;  // (after the lock)
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        for (const uint32_t slot : slots_in_frame_order(cap.fogOf, now, kSkyLag)) {  // (the log's haze)
            const uint64_t f = cap.fogOf[slot];
            cap.fogOf[slot] = 0;
            const uint8_t* p = cap.mapped + uint64_t(slot) * kSkySlotBytes;
            if (cap.slot[slot].fogFrame != f || !stamped(p + kFogAt + cap.slot[slot].fogRowsN * 16, f)) continue;
            const std::string line = fog_line(cap.slot[slot], p);
            if (line.find("lie past 1") != std::string::npos)  // (the clamped samples: which texture they read)
                if (const std::string t = haze_sources_line(cap.slot[slot], p);
                    !t.empty() && t != cap.hazeSaid && ms_now() >= cap.hazeMs + kSkySayEveryMs)
                    cap.hazeSaid = t, cap.hazeMs = ms_now(), hazeSay = t;
            const uint64_t ms = GetTickCount64();
            // (said once and on a change of its numbers to a tenth, at most once a second)
            if (!line.empty() && line != cap.fogSaid && ms >= cap.fogMs + kSkySayEveryMs)
                cap.fogSaid = line, cap.fogMs = ms, fog = line;
        }
        if (const uint64_t pf = skyPassFrame.load(std::memory_order_relaxed);
            skyLog.load(std::memory_order_relaxed) && pf && pf + kSkyLag + 2 >= now && cap.readFrame + 30 < now) {
            const std::string key = "pass";
            if (key != cap.stateKey && GetTickCount64() >= cap.stateMs + kSkySayEveryMs)
                cap.stateKey = key, cap.stateMs = GetTickCount64(),
                ownSay = "d3d12 multiview: sky state: the sky's draw: inside a render pass: yes (its rows not read)\n"
                         "d3d12 multiview: sky own map: own map in force for the right eye: no: the sky's draw is "
                         "inside a render pass";
        }
        for (const uint32_t slot : slots_in_frame_order(cap.eyeOf, now, kSkyLag)) {
            Slot& sl = cap.slot[slot];
            const uint64_t f = cap.eyeOf[slot];
            cap.eyeOf[slot] = 0;
            const uint8_t* p = cap.mapped + uint64_t(slot) * kSkySlotBytes;
            if (sl.eyeFrame != f || !stamped(p + kEyeAt + kEyeRows * 16, f)) continue;
            const SkyEyeProjection eyes[2] = {eye_of(p + kEyeAt, sl.uv, 0), eye_of(p + kEyeAt, sl.uv, 1)};
            // (the grid of the same frame count, else of the count before: a game may record its grid for the next
            // frame before the frame is counted)
            Slot* gs = nullptr;
            const uint8_t* gp = nullptr;
            uint64_t gf = 0;
            const uint32_t before = static_cast<uint32_t>((f - 1) % kSkySlots);
            uint32_t rays = 0;
            if (sl.gridFrame == f && ray_copy(sl, p, f, rays) != -1)
                gs = &sl, gp = p, gf = f;
            else if (cap.slot[before].gridFrame == f - 1 &&
                     ray_copy(cap.slot[before], cap.mapped + uint64_t(before) * kSkySlotBytes, f - 1, rays) != -1)
                gs = &cap.slot[before], gp = cap.mapped + uint64_t(before) * kSkySlotBytes, gf = f - 1;
            if (gs) cap.noGrid = 0;
            // (the grid whose map the sky reads: each sky pipeline's textures against each copy's outputs, in this
            // count and the one before; the first pipeline's names it, every other must read the same grid)
            Slot* cand[2] = {sl.gridFrame == f ? &sl : nullptr,
                             cap.slot[before].gridFrame == f - 1 ? &cap.slot[before] : nullptr};
            const uint8_t* candP[2] = {p, cap.mapped + uint64_t(before) * kSkySlotBytes};
            const uint64_t candF[2] = {f, f - 1};
            // (each candidate's own frame count's eyes: the count before's when its eye rows were read)
            SkyEyeProjection beforeEyes[2] = {eyes[0], eyes[1]};
            if (const Slot& bs = cap.slot[before];
                bs.eyeFrame == f - 1 && stamped(candP[1] + kEyeAt + kEyeRows * 16, f - 1))
                beforeEyes[0] = eye_of(candP[1] + kEyeAt, bs.uv, 0),
                beforeEyes[1] = eye_of(candP[1] + kEyeAt, bs.uv, 1);
            auto own_eyes = [&](int c) -> const SkyEyeProjection(&)[2] {
                return c == 1 && !old_way(256) ? beforeEyes : eyes;
            };
            auto id_of = [&](int c, int k) { return grid_id(*cand[c], candP[c], k, own_eyes(c)); };
            auto pick_for = [&](ID3D12Resource* const* tex, int& which) {
                for (int c = 0; c < 2; ++c) {
                    uint32_t cr = 0;
                    if (!cand[c] || ray_copy(*cand[c], candP[c], candF[c], cr) == -1) continue;
                    if (const int k = pick_copy(*cand[c], candP[c], candF[c], tex); k != -1) return which = c, k;
                }
                return -1;
            };
            ID3D12Resource* readTex[kSources] = {};
            int want = -1, wantAt = -1;
            bool firstTold = false, differ = false;
            double wantEdges[4] = {};
            bool haveWantEdges = false;
            GridId wantId;
            std::string differWhy;
            for (int k = 0; k < sl.pipeN && (k == 0 || !old_way(16)); ++k) {
                if (k > 0 && !firstTold && !old_way(512)) break;  // (the first not told: nothing to compare with)
                const PipeAt& pk = sl.pipes[k];
                const uint8_t* rk = p + kPipeAt + static_cast<uint32_t>(k) * kPipeBytes;
                ID3D12Resource* tex[kSources] = {};
                std::string unused;
                const bool back = !pk.copied || stamped(rk + pk.indexRows * 16, f);
                const int res = back ? resolve(pk, rk, tex, unused, nullptr, f, k) : 0;
                bool anyTex = false;
                for (ID3D12Resource* t : tex) anyTex = anyTex || t;
                if (res == 0 || res == -2 || !anyTex) continue;  // (not told by this pipeline this count)
                int which = -1;
                const int w = gs ? pick_for(tex, which) : -1;
                if (k == 0) {
                    firstTold = true, want = w, wantAt = which;
                    std::copy(std::begin(tex), std::end(tex), std::begin(readTex));
                    if (w >= 0) {
                        haveWantEdges = copy_edges(*cand[which], candP[which], w, eyes, wantEdges);
                        wantId = id_of(which, w);
                    }
                    continue;
                }
                bool same = w == want && which == wantAt;
                double e2[4] = {};
                if (!same && w >= 0 && want >= 0 && old_way(256) && haveWantEdges)  // (by edges in today's eyes)
                    same = copy_edges(*cand[which], candP[which], w, eyes, e2) && same_edges(wantEdges, e2);
                else if (!same && w >= 0 && want >= 0)  // (by what the grids are)
                    same = same_grid(wantId, id_of(which, w));
                if (!same && !differ)
                    differ = true,
                    differWhy = "the sky's pipelines read different grids' maps (dispatch " + std::to_string(want) +
                                (w >= 0 ? " and dispatch " + std::to_string(w) : " and a map of none of them") + ")";
            }
            if (want >= 0) gs = cand[wantAt], gp = candP[wantAt], gf = candF[wantAt];
            // (the first pipeline's textures not told this count: the last rows held a while, as for a missing grid)
            bool tellHold = false;
            if (firstTold)
                cap.noTell = 0;
            else if (gs && sl.pipeN > 0 && !old_way(32))
                tellHold = ++cap.noTell < kNoGridFrames;
            // (measured against the eyes of the grid's own frame count: a grid from the count before against the eyes
            // it was made for, as the left eye reads it then)
            const SkyEyeProjection(&measEyes)[2] = want >= 0 ? own_eyes(wantAt) : eyes;
            SkyGrid grid;
            SkyMeasure m = measure(sl, gs, gp, gf, measEyes, grid, want);
            const uint64_t nowMs = GetTickCount64();
            if (differ) {
                differReads.fetch_add(1, std::memory_order_relaxed);
                m.ok[0] = m.ok[1] = false;
                m.why[0] = m.why[1] = differWhy;
                if (!cap.differSaid && nowMs >= cap.differSayMs + kSkySayEveryMs)
                    cap.differSaid = true, cap.differSayMs = nowMs,
                    switchSay = "d3d12 multiview: sky eye fix: " + differWhy + ": the game's own sky while they do";
            } else if (firstTold) {
                cap.differSaid = false;  // (the next episode said again)
            }
            bool changeHold = false;
            if (gs && !old_way(4) && m.chosen >= 0) {  // (another grid than the count before's)
                ChangeIn in;
                in.writer = hopsWriter.load(), in.writerGen = writerGen.load(), in.draw = sl.draw;
                in.chosen = m.chosen, in.ms = nowMs;
                in.id = want >= 0 ? id_of(wantAt, want) : GridId{};
                std::copy(std::begin(m.edges.grid), std::end(m.edges.grid), std::begin(in.edges));
                std::string why;
                if (change_track(in, changeHold, switchSay, why)) m.ok[0] = m.ok[1] = false, m.why[0] = m.why[1] = why;
            }
            if (gs && skyLog.load(std::memory_order_relaxed)) {  // (the log's grids line)
                std::string key;
                const std::string line = grids_line(*gs, gp, gf, eyes, want, readTex[0], key);
                if (cap.gridsSaid < 8 || (key != cap.gridsKey && nowMs >= cap.gridsMs + kSkySayEveryMs))
                    ++cap.gridsSaid, cap.gridsKey = key, cap.gridsMs = nowMs, gridsSay = line;
                // (what the sky's first pipeline reads through its indices, and the chain past the grid's outputs)
                const SourceAt* range = nullptr;
                std::string reads = "d3d12 multiview: sky eye: the sky reads";
                if (sl.pipeN > 0) {
                    const PipeAt& p0 = sl.pipes[0];
                    for (int k = 0; k < p0.sources; ++k) {
                        uint32_t index = UINT32_MAX;
                        std::string view = "its index rows not copied back";
                        ID3D12Resource* r = p0.copied && !stamped(p + kPipeAt + p0.indexRows * 16, f)
                                                ? nullptr
                                                : source_texture(p0.src[k], p + kPipeAt, index, &view);
                        const dxil::EyeUvSource* src = p0.pipe && static_cast<size_t>(k) < p0.pipe->sources.size()
                                                           ? &p0.pipe->sources[k]
                                                           : nullptr;
                        char at[48] = "";
                        if (p0.src[k].bindless && src)
                            std::snprintf(at, sizeof(at), "%d.%c = %u ", src->row, "xyzw"[src->comp & 3], index);
                        reads += std::string(k ? "; " : " ") + at + "(" + view + "; " + texture_text(r) + ")";
                        if (p0.src[k].bindless && !range) range = &p0.src[k];
                    }
                }
                if (sl.pipeN == 0) reads += " none (no sky drawn)";
                if (reads != cap.readsSaid && nowMs >= cap.readsMs + kSkySayEveryMs)
                    cap.readsSaid = reads, cap.readsMs = nowMs, readsSay = reads;
                // (the indices searched only when the chain changed: a heap's slots, once a second at most)
                if (const std::string ck = chain_key(), chainNowKey = ck + (range ? "r" : "");
                    !ck.empty() && chainNowKey != cap.chainSaid && nowMs >= cap.chainMs + kSkySayEveryMs)
                    cap.chainSaid = chainNowKey, cap.chainMs = nowMs, chainSay = chain_lines(range);
            }
            std::string ownWhy = "not tried";
            if (sky_own_rule_asked() && skyOwn.load(std::memory_order_relaxed)) {  // (the own map's pairs)
                std::string found;
                const std::string why = own_learn(sl, p, f, gs, gp, gf, eyes, found);
                ownWhy = why;
                cap.ownComplete = why.empty();
                if (!found.empty()) ownSay += (ownSay.empty() ? "" : "\n") + found;
                if (why.empty()) {
                    cap.ownWhySaid.clear();
                } else if (why != cap.ownWhySaid && nowMs >= cap.ownWhyMs + kSkySayEveryMs) {
                    cap.ownWhySaid = why, cap.ownWhyMs = nowMs;
                    ownSay += std::string(ownSay.empty() ? "" : "\n") +
                              "d3d12 multiview: sky own map: a read not paired: " + why + " (" +
                              std::to_string(cap.ownN) + " pair(s) in force): an index in no pair reads the game's sky";
                }
            }
            if (skyLog.load(std::memory_order_relaxed)) {  // (the state log: once per episode and on a change)
                std::string key, would;
                (void)state_lines(sl, p, f, gs, gp, gf, eyes, false, key, would);
                // (the summary: whether the right eye reads its own version now, else the first reason)
                std::string sum;
                bool paired = false;
                uint32_t pi = 0, pj = 0;
                if (sl.pipeN > 0 && sl.pipes[0].copied)
                    for (int k = 0; k < sl.pipes[0].sources && !paired; ++k) {
                        uint32_t index = UINT32_MAX;
                        ID3D12Resource* tex = source_texture(sl.pipes[0].src[k], p + kPipeAt, index);
                        for (int i = 0; i < cap.ownN && !paired; ++i)
                            if (tex && cap.own[i].left == index && cap.own[i].lt == tex)
                                paired = true, pi = index, pj = cap.own[i].right;
                    }
                if (!sky_own_rule_asked())
                    sum = "no: ace_multiview_sky_own_map was 0 at launch (with it: " +
                          (would.empty() ? std::string("it would pair") : would) + ")";
                else if (!skyOwn.load(std::memory_order_relaxed))
                    sum = "no: ace_multiview_sky_own_map is 0 now";
                else if (!paired || !ownWhy.empty())  // (every read paired, or none counts)
                    sum = "no: " + (ownWhy.empty() ? would : ownWhy);
                else if (sl.route == kSkyRouteGame)
                    sum = "no: paired, but the sky's draw isn't doubled (the game's pipeline draws its eyes)";
                else if (sl.route < kSkyRoutes && !sl.byTwin)
                    sum = "no: paired, but the right eye is drawn by the game's pipeline";
                else
                    sum = "yes: every read paired (" +
                          [&] {
                              std::string l;
                              for (int i = 0; i < cap.ownN; ++i)
                                  l += (i ? ", " : "") + std::to_string(cap.own[i].left) + " -> " +
                                       std::to_string(cap.own[i].right);
                              return l;
                          }() +
                          "), index " + std::to_string(pi) + " -> " + std::to_string(pj) +
                          (sl.route < kSkyRoutes ? std::string(", ") + kRouteNames[sl.route] : std::string());
                key += "|" + sum.substr(0, sum.find(':'));
                if (sum.compare(0, 3, "yes") != 0) key += sum.substr(0, 60);
                if (key != cap.stateKey && nowMs >= cap.stateMs + kSkySayEveryMs) {
                    cap.stateKey = key, cap.stateMs = nowMs;
                    std::string k2, w2;
                    const std::string lines = state_lines(sl, p, f, gs, gp, gf, eyes, true, k2, w2);
                    if (!lines.empty()) ownSay += (ownSay.empty() ? "" : "\n") + lines;
                    ownSay += std::string(ownSay.empty() ? "" : "\n") +
                              "d3d12 multiview: sky own map: own map in force for the right eye: " + sum;
                }
            }
            // (a frame or a few without the grid, its textures not told, or just after a change: rows kept)
            const bool held = (!gs && ++cap.noGrid < kNoGridFrames) || tellHold || changeHold;
            // (the verdicts start again when the grid's writer or its map's size changes)
            if (const void* w = hopsWriter.load();
                gs && (cap.verdictWriter != w || cap.verdictW != gs->w || cap.verdictH != gs->h)) {
                // (every pipeline judged anew; the tied ones hold the last rows meanwhile, as for a map remade)
                for (auto& [pso, v] : cap.verdicts) {
                    const bool wasTied = v.state == 1;
                    const void* reading = v.pipe;
                    const uint64_t last = v.lastFrame;
                    v = Cap::Verdict{};
                    v.pipe = reading, v.lastFrame = last, v.heldFrom = wasTied ? f : 0;
                }
                cap.verdictWriter = w, cap.verdictW = gs->w, cap.verdictH = gs->h;
            }
            std::string tieWhy, verdictLines;
            const int judged = judge(sl, p, f, verdictLines, tieWhy);
            const bool isTied = judged == 1;
            if (!verdictLines.empty()) verdicts += (verdicts.empty() ? "" : "\n") + verdictLines;
            cap.readMs = GetTickCount64();
            cap.readFrame = f;
            cap.noReadSaid = false;
            if (!held && judged != 2)  // (2: a tied pipeline judged anew, its last rows held)
                if (const std::string r = set_rows(m, grid, measEyes, isTied, tieWhy); !r.empty()) rows = r;
            if (held) continue;
            if (gs) cap.gridSlot = *gs;
            SkyMeasure avg;
            if (cap.line.add(m, GetTickCount64(), avg)) say = line_of(avg, cap.gridSlot);
        }
    }
    {  // (sky draws copied but none read back for a while: their stamp missing)
        std::lock_guard<std::mutex> lock(cap.lock);
        const uint64_t ms = GetTickCount64();
        if (old_way(8)) {
            if (cap.copiedMs && ms < cap.copiedMs + 1000 && ms > cap.readMs + kNoReadMs && !cap.noReadSaid) {
                cap.noReadSaid = true;
                noRead =
                    "d3d12 multiview: sky eye: the sky's rows copied but none read back for 3 s (their stamp not "
                    "there): not measured, the game's own sky";
            }
        } else if (cap.copiedFrame && cap.copiedFrame + 2 >= now && now > cap.readFrame + kNoReadFrames &&
                   !cap.noReadSaid) {  // (in frame counts: a stall of the game's frames isn't a miss)
            cap.noReadSaid = true;
            noRead =
                "d3d12 multiview: sky eye: the sky's rows copied but none read back for 90 frame counts (their stamp "
                "not there): not measured, the game's own sky";
        }
    }
    own_scans();  // (the own map's heap scans asked for, outside cap's lock)
    if (!noRead.empty()) log_line(noRead.c_str());
    if (!gridsSay.empty()) log_line(gridsSay.c_str());
    for (const std::string* t : {&chainSay, &readsSay, &hazeSay, &ownSay})
        for (size_t at = 0; !t->empty() && at != std::string::npos;) {  // (one line each)
            const size_t nl = t->find('\n', at);
            log_line(t->substr(at, nl == std::string::npos ? std::string::npos : nl - at).c_str());
            at = nl == std::string::npos ? nl : nl + 1;
        }
    if (!switchSay.empty()) log_line(switchSay.c_str());
    for (size_t at = 0; !verdicts.empty() && at != std::string::npos;) {
        const size_t nl = verdicts.find('\n', at);
        log_line(verdicts.substr(at, nl == std::string::npos ? std::string::npos : nl - at).c_str());
        at = nl == std::string::npos ? nl : nl + 1;
    }
    if (!say.empty()) log_line(say.c_str());
    if (!rows.empty()) log_line(rows.c_str());
    if (!fog.empty()) log_line(fog.c_str());
}

void sky_eye_slot(uint32_t slot, const float (&h)[2][8]) {
    skySlot[slot % kFrames].store(h[0][0] != 0.0f || h[1][0] != 0.0f || ownInRows.load(std::memory_order_relaxed),
                                  std::memory_order_relaxed);
}
bool sky_eye_slot_remap(uint32_t slot) {
    return skySlot[slot % kFrames].load(std::memory_order_relaxed);
}

void sky_eye_reset_for(ID3D12Device* d) {
    std::lock_guard<std::mutex> lock(cap.setupLock);
    if (cap.device == d) return;
    const bool had = cap.device != nullptr;
    drop_objects();
    if (had) {
        std::lock_guard<std::mutex> ordered(flow.submit);
        {
            std::lock_guard<std::mutex> guard(cap.lock);
            fog_clear();
        }
        std::lock_guard<std::mutex> guard(fm.lock);
        std::lock_guard<std::mutex> records(recordLock);
        bool busy = false;
        for (UINT i = 0; i < kLaneCount; ++i)
            if (!arena.records[i].released(i)) busy = true;
        if (busy) {
            flow.stopped.store(true);
            log_line("d3d12 multiview: stereo volume stopped, old recording not retired");
        } else {
            flow.ready.store(false, std::memory_order_release);
            arena = {};
            flow.owner.Reset();
            flow.stopped.store(false);
            flow.writer = nullptr;
            flow.writerQueue = nullptr;
            flow.writerGeneration = flow.writerFrame = 0;
            fm.twins.clear();
            fm.grid[0].Reset();
            fm.grid[1].Reset();
            fm.memory.Reset();
            fm.clearHeap.Reset();
            fm.seen = 0;
            fm.gen = 0;
            fm.misses = 0;
            fm.born = 0;
            fm.heapGen = 0;
            fm.frame = 0;
            fm.writer = nullptr;
            fm.wrote = false;
            fm.disabled = false;
        }
    }
    cap.device = d;
    if (!had) return;  // (the first session's: the pipelines the game made before it stay found)
    AcquireSRWLockExclusive(&skyLock);
    grids.clear(), draws.clear();
    skyGridsN.store(0, std::memory_order_relaxed), skyDrawsN.store(0, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
}

void sky_eye_rows(float (&h)[2][8]) {
    const bool on = skyFix.load(std::memory_order_relaxed);
    if (static int saidFix = -1; saidFix != (on ? 1 : 0)) {
        saidFix = on ? 1 : 0;
        logf(
            "d3d12 multiview: sky eye fix: in force: %s (ace_multiview_sky_eye_fix=%d, read live)%s", on ? "on" : "off",
            saidFix,
            on && !sky_eye_rule_asked() ? ": the key was 0 at launch: no twin carries the rule, nothing remapped" : "");
    }
    const bool own = skyOwn.load(std::memory_order_relaxed);
    if (static int saidOwn = -1; saidOwn != (own ? 1 : 0)) {
        saidOwn = own ? 1 : 0;
        logf("d3d12 multiview: sky own map: in force: %s (ace_multiview_sky_own_map=%d, %s, read live)%s%s",
             own ? "on" : "off", saidOwn, skyOwnFrom.load(std::memory_order_relaxed),
             own && !sky_own_rule_asked() ? ": the key was 0 at launch: no twin looks the right eye's index up" : "",
             own && on ? "; the stretching fix (ace_multiview_sky_eye_fix) is on too: the own map wins, no remap" : "");
    }
    std::string letGo;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        if (!own) {
            for (int e = 0; e < 2; ++e)
                for (int k = 0; k < 8; ++k) h[e][k] = on ? cap.h[e][k] : 0.0f;
            ownInRows.store(false, std::memory_order_relaxed);
            pair_tex_mirror(false);
        } else {  // (no remap: rows 11 and 13 the right eye's (left, right) index pairs; none matches 0xffffffff)
            letGo = own_check();
            for (auto& row : h) std::fill(std::begin(row), std::end(row), 0.0f);
            const uint32_t none = 0xFFFFFFFFu;
            // (pairs for every sample of the last read or none: an eye never mixes its own map with the other's;
            // 131072 the pairs as they are)
            const bool use = cap.ownComplete || old_way(131072);
            for (int i = 0; i < 4; ++i) {
                const bool have = use && i < cap.ownN;
                float* at = &h[i / 2][4 + (i % 2) * 2];
                std::memcpy(at, have ? &cap.own[i].left : &none, 4);
                std::memcpy(at + 1, have ? &cap.own[i].right : &none, 4);
            }
            pair_tex_mirror(use);
            ownInRows.store(use && cap.ownN > 0, std::memory_order_relaxed);
        }
    }
    for (size_t at = 0; !letGo.empty() && at != std::string::npos;) {
        const size_t nl = letGo.find('\n', at);
        log_line(letGo.substr(at, nl == std::string::npos ? std::string::npos : nl - at).c_str());
        at = nl == std::string::npos ? nl : nl + 1;
    }
}

}  // namespace impl

void set_sky_eye_log(bool on) {
    static int saidOn = -1;
    impl::skyLog.store(on, std::memory_order_relaxed);
    if (saidOn == (on ? 1 : 0)) return;
    saidOn = on ? 1 : 0;
    logf("d3d12 multiview: sky eye: measuring %s (ace_multiview_sky_eye_log=%d)%s", on ? "on" : "off", saidOn,
         on ? ": the sky's shared ray grid against both eyes, a copy of its rows once a frame" : "");
}
void set_sky_eye_fix(bool on) {
    impl::skyFix.store(on, std::memory_order_relaxed);  // (its line once a frame has used it: sky_eye_rows)
    int unset = -1;  // (the first call is the launch's: the measuring and the twins' rule follow it)
    if (impl::skyFixAtLaunch.compare_exchange_strong(unset, on ? 1 : 0) && on)
        log_line(
            "d3d12 multiview: sky eye fix: asked at launch (ace_multiview_sky_eye_fix=1): the sky's grid "
            "measured, the twins' sky reads remapped per eye where one eye's grid serves both");
}
void sky_eye_fix_launch_for_tests(int on) {
    impl::skyFixAtLaunch.store(on, std::memory_order_relaxed);
}
void set_volume_game(bool ace) {
    impl::volumeGame.store(ace, std::memory_order_relaxed);
}
void set_sky_own_map_source(const char* from) {
    if (from) impl::skyOwnFrom.store(from, std::memory_order_relaxed);
}
void set_sky_own_map(bool on) {
    impl::skyOwn.store(on, std::memory_order_relaxed);  // (its line once a frame has used it: sky_eye_rows)
    int unset = -1;  // (the first call is the launch's: the twins' lookup follows it)
    if (impl::skyOwnAtLaunch.compare_exchange_strong(unset, on ? 1 : 0) && on)
        impl::viewAges.store(true, std::memory_order_relaxed),  // (heaps made from now keep their slots' stamps)
            log_line(
                "d3d12 multiview: sky own map: asked at launch (ace_multiview_sky_own_map=1): the sky's grids and "
                "their "
                "chain measured, the twins look the right eye's version of the sky's map up by its index");
}
void sky_own_launch_for_tests(int on) {
    impl::skyOwnAtLaunch.store(on, std::memory_order_relaxed);
    if (on == 1) impl::viewAges.store(true, std::memory_order_relaxed);
}
int sky_own_pairs_for_tests(bool clear) {
    std::lock_guard<std::mutex> lock(impl::cap.lock);
    const int n = impl::cap.ownN;
    if (clear) {
        impl::cap.ownN = 0, impl::cap.ownWhySaid.clear(), impl::cap.ownWhyMs = 0, impl::cap.stateKey.clear(),
        impl::cap.stateMs = 0, impl::cap.ownComplete = false;
        for (auto& m : impl::ownMakers) m.store(nullptr, std::memory_order_relaxed);
    }
    return n;
}
void sky_eye_rows_for_tests(float (&h)[2][8]) {
    impl::sky_eye_rows(h);
}
void sky_eye_reset_for_tests() {
    impl::sky_eye_reset_for(nullptr);  // (as a session of another device: our objects and the remap let go)
    impl::sky_eye_reset_for(impl::device.Get());
}
bool sky_eye_measuring_for_tests() {
    return impl::sky_eye_log_on();
}
bool sky_eye_known_for_tests(const void* pso) {
    return impl::find_in(impl::draws, pso) != nullptr;
}
bool sky_eye_grid_known_for_tests(const void* pso) {
    return impl::find_in(impl::grids, pso) != nullptr;
}
int sky_eye_verdict_case_for_tests(int which, bool control, int* held) {
    using namespace impl;
    static const char keyAt = 0, otherKeyAt = 0;  // (pipeline addresses: A and then B made at A's; one unmeasured)
    const void* key = &keyAt;
    const void* unmeasuredKey = &otherKeyAt;
    // (textures compared by address, never used)
    ID3D12Resource* const map = reinterpret_cast<ID3D12Resource*>(uintptr_t(0x5a5a0000));
    ID3D12Resource* const map2 = reinterpret_cast<ID3D12Resource*>(uintptr_t(0x5a5c0000));
    ID3D12Resource* const other = reinterpret_cast<ID3D12Resource*>(uintptr_t(0x5a5b0000));
    std::vector<HopEntry> savedHops[3];
    uint64_t savedNow = 0, savedPruned = 0;
    {
        std::lock_guard<std::mutex> lock(derivedLock);
        savedNow = chainNow, savedPruned = prunedAt;
        for (int h = 0; h < 3; ++h) savedHops[h] = hops[h];
        hops[0].push_back(HopEntry{map, ~0ull >> 1});  // (never too old)
        skyDerivedN.fetch_add(1);
    }
    auto install = [&](std::pair<uint64_t, uint64_t> hash) {
        auto d = std::make_shared<DrawPipe>();
        d->hash = hash;
        AcquireSRWLockExclusive(&skyLock);
        draws[key] = d;
        skyDrawsN.store(static_cast<uint32_t>(draws.size()), std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&skyLock);
        return std::shared_ptr<const DrawPipe>(d);
    };
    auto slot_of = [&](const std::shared_ptr<const DrawPipe>& d, ID3D12Resource* tex, const char* miss = nullptr) {
        Slot s;
        s.pipeN = 1;
        PipeAt& pa = s.pipes[0];
        pa.pso = key, pa.pipe = d, pa.hash = d->hash, pa.sources = 1;
        pa.src[0].fixed = tex;
        if (miss) pa.miss = miss;
        return s;
    };
    static uint8_t bytes[kSkySlotBytes] = {};
    std::string lines, why;
    // (frames far past the session's: the pipelines judged before no longer drawn lately, none of them counted)
    uint64_t f = frames.load(std::memory_order_relaxed) + 1 + 1000000;
    int result = -1, holds = 0;
    auto read = [&](const Slot& sl, int times) {
        std::lock_guard<std::mutex> lock(cap.lock);
        int r = 0;
        for (int k = 0; k < times; ++k) r = judge(sl, bytes, f++, lines, why), holds += r == 2;
        return r;
    };
    auto state = [&] {
        std::lock_guard<std::mutex> lock(cap.lock);
        return cap.verdicts[key].state;
    };
    const auto a = install({0xA, 0xA});
    if (which == 0) {  // A untied with a slot unread, released, B made at its address, A's slot read late
        readingCheck.store(!control, std::memory_order_relaxed);  // (the control: as 7edfc97b's parent judged)
        oldVerdicts.store(control, std::memory_order_relaxed);
        const Slot aRead = slot_of(a, other), aUnread = aRead;
        read(aRead, kConfirmReads);
        sky_pipeline_made(key);
        const auto b = install({0xB, 0xB});
        read(aUnread, 1);
        read(slot_of(b, map), kConfirmReads + 1);
        result = state();
    } else {
        oldVerdicts.store(control && which != 5, std::memory_order_relaxed);
        if (which == 5) oldWays.store(control ? 128 : 0, std::memory_order_relaxed);  // (its control: no refresh)
        read(slot_of(a, map), kConfirmReads + 1);                                     // (tied)
        if (which == 1) {  // its map remade: the old texture gone, a new one read before the chain learns it
            sky_texture_made(map);
            read(slot_of(a, map2), 2);
            derive({map2}, 0);
            read(slot_of(a, map2), kConfirmReads + 1);
            result = state();
        } else if (which == 2) {  // one read that can't tell
            read(slot_of(a, map, "a sample's texture descriptor isn't one we follow"), 1);
            result = state();
        } else if (which == 5) {  // the map in hop 1 (an upscaling's) with the chain's walk closed: kept while read
            {
                std::lock_guard<std::mutex> lock(derivedLock);
                hops[0].clear(), hops[1].push_back(HopEntry{map2, chainNow});
            }
            ID3D12Resource* const junk = reinterpret_cast<ID3D12Resource*>(uintptr_t(0x5a5d0000));
            read(slot_of(a, map2), kConfirmReads + 1);  // (tied)
            const uint64_t base = chainNow;
            for (int k = 1; k <= 20; ++k) {  // (frame counts go on, the grid's writer only: hop 1 not seen again)
                derive({junk}, 0, nullptr, base + static_cast<uint64_t>(k));
                read(slot_of(a, map2), 1);
            }
            result = state();
        } else if (which == 3) {  // another pipeline carrying the rule drawn unmeasured
            sky_rule_twin(unmeasuredKey);
            unmeasured(unmeasuredKey, "a test's");
            {
                std::lock_guard<std::mutex> lock(cap.lock);  // (at the case's frames, as a draw this frame would be)
                if (const auto it = cap.unmeasured.find(unmeasuredKey); it != cap.unmeasured.end())
                    it->second.lastFrame = f;
            }
            result = read(slot_of(a, map), 1);
            AcquireSRWLockExclusive(&skyLock);
            ruled.erase(unmeasuredKey);
            skyRuledN.store(static_cast<uint32_t>(ruled.size()), std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&skyLock);
        }
    }
    readingCheck.store(true, std::memory_order_relaxed);
    oldVerdicts.store(false, std::memory_order_relaxed);
    if (which == 5) oldWays.store(0, std::memory_order_relaxed);
    if (held) *held = holds;
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        cap.verdicts.erase(key);
        cap.unmeasured.erase(unmeasuredKey);
    }
    AcquireSRWLockExclusive(&skyLock);
    draws.erase(key);
    skyDrawsN.store(static_cast<uint32_t>(draws.size()), std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&skyLock);
    std::lock_guard<std::mutex> lock(derivedLock);
    size_t n = 0;
    for (int h = 0; h < 3; ++h) hops[h] = savedHops[h], n += hops[h].size();
    chainNow = savedNow, prunedAt = savedPruned;
    skyDerivedN.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
    return result;
}
void sky_eye_miss_for_tests(int n) {
    const uint64_t f = impl::frames.load(std::memory_order_relaxed) + 1;
    impl::missFrom.store(n > 0 ? f : 0), impl::missTo.store(n > 0 ? f + static_cast<uint64_t>(n) - 1 : 0);
}
int sky_eye_change_case_for_tests(bool control, int* alternatingAfter, int* madeAgainSaid, bool readBetween) {
    using namespace impl;
    static const char writerAt = 0;  // (a fake grid writer's address)
    const void* w = &writerAt;
    oldWays.store(control ? (readBetween ? 2048 : 1024) : 0, std::memory_order_relaxed);
    GridId a, b;  // (two grids of other shapes)
    a.ok = b.ok = true;
    for (int k = 0; k < 6; ++k) a.shape[k] = k < 3 ? 1.0 : 0.0, b.shape[k] = k < 3 ? 2.0 : 0.3;
    const uint64_t t0 = GetTickCount64() + 100000;  // (its own clock)
    int changedSaid = 0, madeAgain = 0;
    auto read = [&](const GridId& id, int chosen, uint64_t ms) {
        ChangeIn in;  // (the writer as the chain has it now: none between its release and the next one's dispatch)
        in.writer = hopsWriter.load(), in.writerGen = writerGen.load(), in.chosen = chosen, in.id = id, in.ms = ms;
        bool hold = false;
        std::string say, why;
        std::lock_guard<std::mutex> lock(cap.lock);
        change_track(in, hold, say, why);
        changedSaid += say.find("the sky's grid changed (") != std::string::npos ? 1 : 0;
        madeAgain += say.find("is another pipeline made at its address") != std::string::npos ? 1 : 0;
    };
    derive({}, 0, w);                                                                             // (the writer seen)
    for (int k = 0; k < 4; ++k) read(k % 2 ? b : a, k % 2, t0 + 100 * static_cast<uint64_t>(k));  // (back and forth)
    sky_grid_forget(w);                     // (released; another made at its address and seen)
    if (readBetween) read(a, 0, t0 + 400);  // (a frame's read while none is known)
    derive({}, 0, w);
    changedSaid = 0;
    read(a, 0, t0 + 500);
    read(b, 1, t0 + 600);  // (one real change)
    {
        std::lock_guard<std::mutex> lock(cap.lock);
        if (alternatingAfter) *alternatingAfter = cap.alternating ? 1 : 0;
        if (madeAgainSaid) *madeAgainSaid = madeAgain;
        cap.lastWriterSeen = nullptr;
        cap.haveLast = cap.alternating = false, cap.changeMs.clear(), cap.changeHold = 0, cap.changeSayMs = 0;
        cap.chosenWriter = nullptr;
    }
    sky_grid_forget(w);
    oldWays.store(0, std::memory_order_relaxed);
    return changedSaid;
}
uint64_t sky_eye_differ_reads_for_tests() {
    return impl::differReads.load(std::memory_order_relaxed);
}
void sky_eye_old_for_tests(int ways) {
    impl::oldWays.store(ways, std::memory_order_relaxed);
}
bool sky_eye_chain_cap_for_tests(int n) {
    using namespace impl;
    std::vector<HopEntry> saved[3];
    bool savedSaid = false;
    {
        std::lock_guard<std::mutex> lock(derivedLock);
        for (int h = 0; h < 3; ++h) saved[h] = hops[h], hops[h].clear();
        savedSaid = capSaid, capSaid = false;
    }
    std::vector<ID3D12Resource*> fake;  // (compared by address, never used)
    for (int k = 0; k < n; ++k) fake.push_back(reinterpret_cast<ID3D12Resource*>(uintptr_t(0x6a000000 + k * 0x100)));
    for (ID3D12Resource* r : fake) derive({r}, 0);
    std::lock_guard<std::mutex> lock(derivedLock);
    const bool capWasSaid = capSaid;
    size_t total = 0;
    for (int h = 0; h < 3; ++h) hops[h] = saved[h], total += hops[h].size();
    capSaid = savedSaid;
    skyDerivedN.store(static_cast<uint32_t>(total), std::memory_order_relaxed);
    return capWasSaid;
}
uint64_t sky_eye_copies_for_tests() {
    return impl::skyCopies.load(std::memory_order_relaxed);
}
void sky_made_now_for_tests(const void* r) {
    AcquireSRWLockExclusive(&impl::madeLock);
    impl::madeAge[r] = impl::view_age_tick();
    impl::madeAny.store(true, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&impl::madeLock);
}
uint64_t sky_own_scans_for_tests() {
    return impl::ownScans.load(std::memory_order_relaxed);
}
void sky_rows_hook_for_tests(int n) {
    impl::rowsHookDrop.store(n, std::memory_order_relaxed);
}
void view_ages_for_tests(int on) {
    impl::viewAges.store(on != 0, std::memory_order_relaxed);
}
void view_ages_copy_fresh_for_tests(bool fresh) {
    impl::viewAgesCopyFresh.store(fresh, std::memory_order_relaxed);
}
bool sky_own_rows_hold_pairs_for_tests() {
    if (!impl::constantsMapped) return false;
    for (uint32_t slot = 0; slot < impl::kFrames; ++slot) {
        uint32_t r[8];
        const uint8_t* at = impl::constantsMapped + (slot * impl::kViewsPerFrame + 1) * kCbvBytes;
        std::memcpy(r, at + (dxil::kSkyRow + 1) * 16, 16);
        std::memcpy(r + 4, at + (dxil::kSkyRow + 3) * 16, 16);
        for (const uint32_t v : r)
            if (v && v != 0xFFFFFFFFu) return true;
    }
    return false;
}

}  // namespace simqvfr::mv12
