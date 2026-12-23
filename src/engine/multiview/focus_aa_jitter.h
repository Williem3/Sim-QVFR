// What other files use from focus_aa_jitter.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/post_chain.h"

namespace simqvfr::mv12 {
namespace impl {

inline bool aa_auto() {
    return opts.focusAa && (opts.focusAaFlags & kFocusAaAuto);
}
extern std::mutex projLock;
extern std::unordered_map<uint64_t, std::shared_ptr<const dxil::ProjectionPair>> projOfVs;
constexpr uint32_t kProjSlots = 16, kProjBytes = 512, kProjLag = 3, kProjStampAt = 320, kProjZAt = 336;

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
    bool slotZ[kProjSlots][2] = {};           // ... with each eye's z row (frame generation's depth terms)
    JitterSequence seq[2];
    OffsetJitter offsets;  // both eyes' drawn offset terms, frame by frame (the jitter's source)
    float lastView[2][4][4] = {};
    uint64_t lastViewFrame[2] = {};
    std::deque<uint64_t> cuts;  // frames (+1) a view jumped in (either eye)
    uint64_t cutTaken[2] = {};  // the last cut each eye's focus_aa reset for
    uint64_t logged = 0;        // diagnostic lines written (focus_aa_jitter_log)
    bool nonZero = false;
    std::string why = "no frame read yet";  // why the jitter is 0, when it is
    // Frame generation's: each eye's own drawn offsets (y less its own mean: an eye's y may run the other way) and the
    // content's shift they give (eye px); the depth terms from each eye's z and w rows; the rows of the last frame.
    OffsetJitter fgOff[2];
    JitterSequence fgSeq[2];
    bool termsKnown[2] = {};
    double terms[2][2] = {};
    double termsResidual[2] = {};
    std::string termsWhy[2] = {"no frame read yet", "no frame read yet"};
    JitterRows fgRows[2] = {};  // (the first hand-over's line: drawn and plain)
    bool fgRowsKnown = false;
};
extern ProjCap proj;
void proj_reset_for(ID3D12Device* d);
bool proj_setup();
void proj_read(const Geometry& g);
bool proj_jitter(int eye, uint64_t frame, float (&out)[2], bool& cut, std::string& why);
// After our own work in the game's list: the game's heaps, compute arguments, pipeline and graphics tables put back.
void restore_after_ours(List* l, ListState& s);
int aa_input_kind(DXGI_FORMAT f);
inline void aa_not_run(int eye, const char* why) {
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
extern std::atomic<uint64_t> aaSiteSeen[kAaSites], aaSiteDone[kAaSites];
extern std::atomic<ID3D12Resource*> aaKindRoom[3];
extern std::atomic<uint64_t> aaRanFrame[2];
extern std::atomic<uint64_t> aaRanMs[2];
extern std::atomic<uint64_t> aaRecFrame[2];
extern std::atomic<bool> aaCloseFailForTests, aaRanAtRecordForTests;
bool closed_state(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out);
bool closed_state_exact(ID3D12Resource* r, UINT sub, const void* ours, D3D12_RESOURCE_STATES& out, const char*& why);
bool state_in_list(const ListState& s, ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out);
ID3D12Resource* aa_room_pick(int kind, const char*& why);

// focus_aa's work queued at its trigger (aa_run): what the trigger saw, run in our deferred list right after the
// game's whole submission (aa_deferred), the rooms' states from that queue's book (StateBook).
struct AaJob {
    const void* gameList = nullptr;  // (identity only) the list the trigger was seen on
    int eye = 0;
    ID3D12Resource* in[3] = {};  // the room textures: colour, depth, vectors
    ID3D12Resource* target = nullptr;
    float jitter[2] = {}, motionScale[2] = {1, 1};
    float measured[2] = {};  // the eye's measured jitter (proj_jitter) at the trigger, `measuredKnown`
    bool measuredKnown = false;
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
    // Focus textures: the set its list took at its reset (its inputs and hand-back read there in our deferred list)
    std::shared_ptr<const CompSet> comp;
    uint64_t compEpoch = 0;
    uint32_t compSlot = 0;
    uint32_t shiftSlot = UINT32_MAX;  // focus quality: the slot whose shift drew its image (at its submission)
    bool shiftFollowed = false;       // ... followed: its list's slots before the trigger below
    uint32_t shiftListSlots = 0, shiftListLast = UINT32_MAX;
};

}  // namespace impl
}  // namespace simqvfr::mv12
