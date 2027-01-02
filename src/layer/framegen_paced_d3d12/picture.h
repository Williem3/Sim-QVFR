// The D3D12 paced frame generator's picture (stage 2): what a generated frame is made from, taken at the game's xrEndFrame
// (picture.cpp), and how the presenter makes it (moves.cpp, with the warp of warp.h).
//
// Inputs, game-agnostic: the composed eyes of the layer's output chain (their tangents, the focus view's window and turn,
// as the composition recorded them) and each view's vectors and depth from the game's mod (games/adapter.h framegen_view,
// motion12 / depth12): any D3D12 mod that hands them gets generated frames. The poses and tangents of the frame before
// are the engine's own history (EyeRecord). Vectors and depth from the core's multi-view rings (engine/multiview,
// framegen_lease.h) are leased and read where they are; a mod's own textures are copied on the game's queue at its
// xrEndFrame (a copy, no wait) into slots of ours that our queue no longer reads.
//
// Keys: [experiment] framegen_paced_picture=paced (the default: the warp; copy: each frame twice), framegen_mode
// (copy, extrapolate, interpolate: Picture Perfect, live), framegen_paced_dump=N (the N-th game frame with complete
// inputs written to the log folder once; 0 off, the default).
//
// The copy of the inputs is ported from Sim-QVFR (layer/framegen.cpp) and AMS2 QVFR (src/proxy/framegen.cpp), PolyForm
// Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "layer/framegen_paced_d3d12/flow.h"
#include "layer/framegen_paced_d3d12/warp.h"
#include "xr.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

struct Kept;
struct Chain;
struct Dump;  // dump.h

struct PictureSettings {
    bool warps = false;              // framegen_paced_picture=paced and framegen_mode not copy
    bool interpolate = false;        // framegen_mode=interpolate (Picture Perfect)
    bool sharp = true, head = true;  // the sharp reads, the eyes' own move: on in play
    uint64_t dumpFrame = 0;          // framegen_paced_dump
    uint32_t dumpCount = 1;          // framegen_paced_dump_count: that many frames in a row (1-4)
    bool flow = false;               // framegen_flow: NVIDIA's optical flow where the card has it (flow.h)
    bool thin = true;                // framegen_paced_d3d12_thin (warp.h set_thin; live)
    bool reactive = true;            // framegen_paced_d3d12_reactive (warp.h set_reactive; live)
    bool fromBefore = true;          // framegen_paced_d3d12_from_before (warp.h set_from_before; live)
    bool dark = false;               // framegen_paced_d3d12_dark (warp.h set_dark; live; off by default)
};
// The start's keys (framegen_paced_picture, framegen_paced_dump) and the live mode (FramegenMode as an int).
PictureSettings picture_settings_of(const wchar_t* ini, int framegenMode);
void set_picture_settings(const PictureSettings& now);  // any thread; live
PictureSettings picture_settings();

enum class Input { Ready, Skip, NoImage, NoVectors };  // Skip: this frame only (the first one, a jump)
const char* input_text(Input i);                       // for the log
// Why a frame's inputs were not complete, each frame its own (the second's line counts them).
enum class Why {
    Complete,
    NoComposedEyes,  // a menu, loading, or QVFR not composed by the layer
    EyeNotShown,     // the eye's swapchain has no stand-in shown in the frame (a depth swapchain, none of its images)
    EyeMisfit,       // the composed eye is not inside its swapchain
    NoVectors,       // the mod handed no vectors for the view
    NotFresh,        // the mod's vectors are of another frame, or were handed already
    DepthUnknown,    // vectors without depth: its terms not known yet
    FirstFrame,      // no frame of the game with inputs just before it
    Jump,            // the eye moved over 0.5 m in a frame: the tracking space changed
    Rewritten,       // a ring entry held the next frame by the time it was leased
    NotCopyable,     // a mod's own vectors or depth the engine can't copy (a depth-stencil, samples, too small)
    CopyNotMade,     // no free copy slot or list (our queue still reads them)
    SizeChanged,     // a view's or the eye's size changed since the frame before (live eyes): this frame twice
    kCount
};
const char* why_text(Why w);
Input input_of_why(Why w);

// An eye of the game's last frame, for the next one's head motion and the views' tangents before.
struct EyeRecord {
    XrTime time = 0;
    XrSpace space = XR_NULL_HANDLE;
    warp12::Pose pose;
    float outerTan[4] = {}, focusTan[4] = {};
    float focusTurn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    bool focus = false;
};

// Slots of copies of a mod's own vectors and depth (not the core's rings), made on the game's queue. A slot is free when
// no frame holds it and our queue's fence passed its last read.
inline constexpr int kCopySlots = 3;
struct CopySlot {
    struct View {
        Microsoft::WRL::ComPtr<ID3D12Resource> motion, depth, reactive;
    } views[4];
    std::atomic<int> frames{0};
    std::atomic<uint64_t> read{0};    // our queue's last list that read it
    std::atomic<uint64_t> copied{0};  // the copy fence's value of the last copy into it
};

struct PictureCounts {
    uint64_t frames = 0, ready = 0, leased = 0, copied = 0, copyFailed = 0;  // game frames; their inputs
    uint64_t drawn = 0, failed = 0, generated = 0, back = 0;                 // eyes; pictures (moved back)
    uint64_t backoffs = 0;  // times the warp paused for a passing cause
    uint64_t retired = 0;   // copy textures made again on a size change
    uint64_t lostToFault = 0;      // copy slots (and their lists) lost to a fault while their copies were recorded
    uint64_t droppedInFlight = 0;  // (the tests' control: textures let go while their copy still ran)
    uint64_t whys[(int)Why::kCount] = {};                                    // game frames by why (Complete among them)
    double warpGpuMs = 0;                                                    // of the submissions that warped
    uint64_t warpSubmissions = 0;
};

// Only accepted frames become predecessors. GPU ownership, poison flags and work counts stay live.
struct PictureHistory {
    EyeRecord record[2];
    uint32_t viewW[4] = {}, viewH[4] = {}, eyeW[2] = {}, eyeH[2] = {};  // the sizes of the frame before
    XrTime lastTime = 0;  // the game's last frame's
    int readyRow = 0, missingRow = 0;
    Input missing = Input::NoImage;
    Why why = Why::NoComposedEyes;  // the last frame's
    bool ready = false;
    uint64_t withInputs = 0;  // game frames with complete inputs (framegen_paced_dump counts them)
    // framegen_paced_dump live: its value when last seen, and the first frame (withInputs) of the dump it asked for
    uint64_t dumpAsked = 0, dumpFrom = 0;
    void forget_inputs();
};

// What the engine keeps for the picture, per session. Lock order: the layer's quad.mutex before `m`; `m` before the
// engine's g.m and mv12's fg.lock; nothing of the engine's held while it is taken.
struct SessionPicture : PictureHistory {
    SessionPicture();
    ~SessionPicture();
    SessionPicture(const SessionPicture&) = delete;
    SessionPicture& operator=(const SessionPicture&) = delete;

    std::mutex m;
    bool misfitLogged = false, notShownLogged = false, formatLogged = false, copyLogged = false, firstLogged = false;
    bool reactiveSaid = false, reactiveLogged = false;  // the reactive mask's lines, once each
    std::array<std::shared_ptr<CopySlot>, kCopySlots> slots;
    // The copies' lists on the game's queue: an allocator each, free once the copy fence (ours, signalled on the game's
    // queue right after the list: a Signal, never a Wait) passed its value. Nothing of the caller's needed for it.
    struct GameList {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        uint64_t value = 0;
    };
    GameList gameLists[kCopySlots];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> gameList;
    Microsoft::WRL::ComPtr<ID3D12Fence> copyFence;
    uint64_t copyValue = 0;  // the last reserved (a reservation lost to a fault or refused is never signalled)
    std::atomic<uint64_t> copySent{0};  // the last signalled on the game's queue: what the session's end waits for
    std::atomic<bool> copyUntracked{false};  // Execute without a proven Signal: keep all affected resources
    // A slot's textures made again on a size change: kept until the game queue's last copy into them and our queue's
    // last read of them have passed.
    struct Retired {
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        uint64_t copied = 0, read = 0;
    };
    std::vector<Retired> retired;
    int reservedSlot = -1;       // a copy reserved and not settled yet (left so by a fault: that slot is lost)
    bool recordFaulted = false;  // a fault unwound through the copies' recording (record_owned's __finally saw it)
    int secondCallerLogs = 0;
    bool slotLost[kCopySlots] = {};
    PictureCounts counts, logged;
    uint64_t noneFreeLogged = 0, skippedLogged = 0, rewrittenLogged = 0;  // mv12's lease counts at the last line
    // The presenter's.
    warp12::Warp warp;
    flow12::Flow flow;
    struct Eyes {  // where the eyes were in a refresh (xrLocateViews), for their own move
        int64_t slot = 0;
        XrSpace space = XR_NULL_HANDLE;
        XrVector3f at[2] = {};
    } eyes[8];
    // Failures of the eyes not drawn in the list being recorded; in a row, by kind (moves.cpp picture_submitted).
    warp12::Failure frameFailure = warp12::Failure::None;
    const char* frameFailWhy = "";
    int faultsRow = 0, passingRow = 0;
    int64_t backoffUntil = 0;  // a passing cause: no warp before this slot
    int backoffLogs = 0;
    bool broken = false;         // a fault: no warp until the game restarts
    std::vector<std::unique_ptr<Dump>> dumps;  // framegen_paced_dump's: dumpCount frames in a row, once
};

// What a game frame's generated pictures are made from. Its leases and its copy slot are let go when it goes (the last
// FramePtr), with the value of our queue's last list that read them.
struct FramePicture {
    FramePicture() = default;
    FramePicture(const FramePicture&) = delete;
    FramePicture& operator=(const FramePicture&) = delete;
    ~FramePicture();
    void give_back();  // its leases and copy slot let go, with the value of our queue's last list that read them
    void reset();      // ... and every field as a new one's (take_picture starts with it)

    bool moves = false, dump = false;
    uint64_t dumpAt = 0;  // the game frame with inputs it is (framegen_paced_dump counts them)
    uint64_t mvFrame = 0;  // the multiview frame its leased ring entries hold (0: not leased, copies of the mod's own)
    warp12::EyeSource eye[2];
    int eyeUse[2] = {-1, -1};       // into the frame's uses
    std::vector<int> useViews;      // per use: the layers' images in it
    int layer = -1;                 // the eyes' layer in the frame's Kept
    XrVector3f place[2] = {};       // the eyes as the game drew them
    XrVector3f drawnDrift[2] = {};  // the eyes' own move the last picture was drawn with (metres, the layers' space)
    float moved = 0;                // how far the image last given to the runtime was moved on
    std::atomic<uint64_t> read{0};
    // Let go at the end.
    Microsoft::WRL::ComPtr<ID3D12Fence> ours;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> leased;
    std::shared_ptr<CopySlot> slot;
};
using FramePicturePtr = std::shared_ptr<FramePicture>;

// The use of a frame's swapchain: its stand-in (picture.cpp has Frame::Use in state.h; these are its parts).
struct PictureUse {
    const Chain* chain = nullptr;
    int image = 0;
};

// At the game's xrEndFrame, with no lock of the engine's held: the frame's inputs into `out`. The mod's framegen_view
// and every touch of its textures run with no lock of ours held either (a fault there leaves none held for good). `uses` the frame's
// swapchains as the engine found them; `armed` frame generation is on; `ours` our queue's fence; `gameQueue` for a
// mod's own textures' copies. With `staged`, the caller publishes the history after its game Signal.
Input take_picture(SessionPicture& sp, ID3D12Device* device, ID3D12CommandQueue* gameQueue, ID3D12Fence* ours,
                   const Kept& kept, const std::vector<PictureUse>& uses, XrTime time, bool armed, FramePicture& out,
                   PictureHistory* staged = nullptr);
// (the tests) the controls: the mod's framegen_view called with sp.m held, as before; a copy slot's old texture let
// go at once on a size change, as before.
void picture_gather_under_lock_for_tests(bool on);
void picture_retire_for_tests(bool on);
void picture_fault_in_copy_for_tests(bool on);  // a fault while the copies are recorded (a mod's texture)
void picture_keep_list_for_tests(bool on);      // the control: the list a fault left open kept, as before
// The history and the inputs forgotten (frame generation off, a session's end, a change of the tracking space).
void forget_picture(SessionPicture& sp);
// "Ready": a few frames in a row had their inputs (the warp is worth arming); else why not.
bool picture_ready(SessionPicture& sp, Input& missing, Why& why);  // (and the last frame's why)

// ---- the presenter (moves.cpp)

// The share of its vectors' span a frame is moved on by in `slot` (0: shown as the game drew it), and whether that
// needs a new picture. `stepNs` the game's time between this frame's start and the one's before (0: not known).
float picture_fraction(const SessionPicture& sp, const FramePicture& p, int64_t slot, int64_t due, int64_t before,
                       int64_t periodNs, int64_t stepNs, bool& draw);
// The frame was taken: the warp's pipeline, the sharp reads, frame N's tone (both eyes), with framegen_flow the optical
// flow's tone and turned. Then, once that list is sent with `ours` at `value` (0: it was not), picture_prepared: the
// flow's runs go to the unit.
bool prepare_picture(SessionPicture& sp, ID3D12GraphicsCommandList* list, ID3D12Device* device, FramePicture& p,
                     const std::vector<PictureUse>& uses);
void picture_prepared(SessionPicture& sp, ID3D12Fence* ours, uint64_t value);
// Swapchain `use` of the frame (its stand-in), moved on by `fraction`, into the runtime's image `real` (RENDER_TARGET,
// left so). Eyes that can't be warped are copied; the rest of the image too where another layer shows a part of it.
// `queue` ours, before `list` is sent: an eye's optical flow that is through gets its Wait there. Returns the eyes
// moved.
int record_moved(SessionPicture& sp, ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, FramePicture& p,
                 const std::vector<PictureUse>& uses, int use, ID3D12Resource* real, uint32_t realMips, float fraction);
// Where the eyes are in `slot` (the runtime's xrLocateViews, null: not known), kept for the slots after it.
void locate_eyes(SessionPicture& sp, PFN_xrLocateViews locate, XrSession session, XrSpace space, int64_t slot,
                 XrTime time);
// The eyes' own move from the frame's slot `due` to `slot` (metres, the layers' space), into the eye sources' drift.
// Returns its length for eye 0 (the log's).
float drift_eyes(SessionPicture& sp, FramePicture& p, int64_t due, int64_t slot);
// The kept projection layer's eye poses: moved by the drift the picture was drawn with, or (`moved` false) as the game
// drew them. The runtime turns the picture from there.
void place_eyes(FramePicture& p, Kept& kept, bool moved);
// The list that read the frame was sent in `slot`: done once `ours` reaches `value` (0: not sent). `moved` / `failed`:
// its eyes warped and not (the latter copied as the game drew them), by `fraction`. Three failures in a row: a fault
// (warp.h Failure) ends the warp for the session; a passing cause pauses it for a while, then it is tried again. Also
// writes a finished dump.
void picture_submitted(SessionPicture& sp, FramePicture& p, ID3D12Fence* ours, uint64_t value, int moved, int failed,
                       float fraction, int64_t slot);
// A submission that warped took `gpuMs` on the GPU (our queue's timestamps), for the second's line.
void picture_gpu(SessionPicture& sp, double gpuMs);
// The second's line ("framegen paced d3d12: picture: ..."), under no engine lock.
void log_picture(SessionPicture& sp, double seconds);
// Everything of the picture let go (the session's end; our queue idle).
void release_picture(SessionPicture& sp);

}  // namespace simqvfr::layer::framegen_paced_d3d12
