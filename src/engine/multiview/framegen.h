// What other files use from framegen.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

constexpr int kFgRing = 3;
struct FgEntry {
    ComPtr<ID3D12Resource> motion, depth, reactive;
    uint32_t w = 0, h = 0;
    FgTag tag;
    uint64_t projFrame = 0;  // the frame (+1) its draws were recorded in (the jitter's)
    float density[2] = {1, 1};
    int32_t reactiveBits = 0;
    // (the first hand-over's line)
    uint32_t base[3][2] = {};
    int formats[3] = {}, oursFormats[3] = {};
    bool depthStaged = false;
    const char* reactiveWhy = "";
    float coreShift[2] = {};  // a focus view's: focus quality's shift its image was drawn with (focus px), told too
    float frameMs = 0;        // an eye's: the game's FSR frame delta handed with it (fg_frame_ms; 0: none)
    bool scaled = false;      // an eye's: its vectors made render px by the scale pass (fg_eye_scale)
    bool maskHanded = true;   // live rings: the mask texture kept, not handed this frame (the game gave none)
    bool sizeChanged = false;  // live rings: its size differs from the eye's copy before (fg_size_switched)
    float scale[2] = {1, 1};  // ... by this scale
};
struct FgView {
    FgEntry ring[kFgRing];
    int next = 0;
    uint64_t seq = 0, handedSeq = 0, lastMade = 0;
    bool said = false;
};
struct FgNote {  // focus_aa's last output for an eye (under fg.lock)
    ComPtr<ID3D12Resource> vectors, depth;
    uint32_t w = 0, h = 0;
    int reset = 0;
    float density[2] = {1, 1};
    // The box's origin in the eye (eye px) and its move this frame (focus px): the vector check's.
    float origin[2] = {};
    float shift[2] = {};
    bool fresh = false;  // set by focus_aa, taken by fg_focus_after
};
// The eyes' scale pass (fg_eye_scale): its pipeline and a ring of descriptors of its own (under fg.lock).
constexpr uint32_t kFgScaleDescs = 64;  // 2 a pass: 32 passes before a slot is written again
struct FgScalePass {
    ID3D12Device* device = nullptr;  // (identity: the session's device its objects were made on, fg_session)
    bool ready = false;
    std::string why = "not made yet (no session)";
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT step = 0, next = 0;
    uint64_t passes = 0, refused = 0;
    bool said[2] = {};
    // Each descriptor pair's last use (the frame +1): a pair written again within kFgScaleReuseFrames of it could
    // still be read by a list of the game's in flight (said once; with one pass an eye a frame, 16 frames apart).
    uint64_t usedFrame[kFgScaleDescs / 2] = {};
    bool reuseSaid = false;
};
constexpr uint64_t kFgScaleReuseFrames = 8;
// The vector check ([experiment] mv12_framegen_vector_check, a diagnostic): a patch of an eye's ring and of its focus
// view's, copied in our deferred list into a read-back buffer of ours, read a few frames later (under fg.lock).
constexpr uint32_t kFgCheckSlots = 4, kFgCheckPatch = 16, kFgCheckPitch = 256,
                   kFgCheckPatchBytes = kFgCheckPitch * kFgCheckPatch;  // (a 512-aligned placement)
struct FgCheck {
    ComPtr<ID3D12Resource> readback;  // kFgCheckSlots x 2 patches
    uint8_t* mapped = nullptr;
    struct Slot {
        bool pending = false;
        // Our deferred list that recorded it, and the fence value it was submitted with (fg_check_submitted): read
        // only once the fence passed it (never before: a stale read-back would give a wrong verdict).
        const void* list = nullptr;
        ComPtr<ID3D12Fence> fence;
        uint64_t value = 0;
        uint64_t frame = 0;  // the frame (+1) it was recorded in
        int eye = 0;
        DXGI_FORMAT format[2] = {};  // the eye ring's and the focus ring's vectors
        float density[2] = {1, 1}, shift[2] = {};
    } slots[kFgCheckSlots];
    uint32_t next = 0;
    ULONGLONG lastMs = 0;
    uint64_t lines = 0, pass = 0, check = 0, still = 0, dropped = 0;
    bool failedSaid = false, linesClosed = false;
    ID3D12Device* device = nullptr;  // (the read-back buffer's)
};
struct Fg {
    std::mutex lock;
    FgView views[4];
    FgNote notes[2];
    ComPtr<ID3D12Resource> stage;  // a depth-stencil depth copied whole first (D3D12 copies those only whole; one for
                                   // both eyes: each use ends in COPY_DEST on one queue)
    uint64_t imageFrame = 0;          // the frame the focus image handed last was drawn in (+1)
    // since the process started, and since the last per-second line
    uint64_t eyeCopies = 0, focusCopies = 0, refusedState = 0, refusedOther = 0, handed[4] = {}, freshN[4] = {};
    uint64_t secEye = 0, secFocus = 0, secRefusedState = 0, secRefusedOther = 0, secHanded[2] = {}, secFresh[2] = {};
    uint64_t secWhy[kFgWhys] = {};
    std::string lastRefusal;
    ULONGLONG secondStart = 0;
    uint64_t ownSeen[5] = {};
    bool shedding = false;  // the memory guard shed our rings (until it restores)
    uint64_t sheds = 0, focusWithoutEyes = 0;
    FgScalePass scalePass;
    FgCheck check;
};
extern Fg fg;
// (framegen.cpp; [experiment] framegen_msaa_vectors fills the eyes' ring with them too, under fg.lock)
bool fg_shed_check();
int fg_entry_for_copy(const FgView& v);
bool fg_texture(ComPtr<ID3D12Resource>& t, uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_STATES state,
                D3D12_RESOURCE_FLAGS flags);

}  // namespace impl
}  // namespace simqvfr::mv12
