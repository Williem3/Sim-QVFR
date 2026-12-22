// What other files use from screen_masks.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/post_chain.h"

namespace simqvfr::mv12 {
namespace impl {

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
extern std::mutex maskLock;
extern std::map<int, MaskKey> maskKeys;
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
    // A depth derivative (mask_depth_derived): `ours` is our one-slice copy of the scene depth's slice 1, not a mask.
    bool depth = false;
    // The focus textures' set its focus views were last written for (0: slice 1): a table of a frame slot made for
    // another set doesn't name it (the eye mask that frame, counted).
    uint64_t epoch = 0;
};
extern std::unordered_map<ID3D12Resource*, Produced> maskProduced;
// The tables as last written: each resolved slot's room (held) and view; a heap made later gets them in all its slots.
struct TableEntry {
    int slot = 0;
    ComPtr<ID3D12Resource> room;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
};
extern std::vector<TableEntry> maskTables;
extern std::atomic<uint64_t> maskBitsNow;
extern std::atomic<uint64_t> maskProducerDraws, maskProducerRefused, maskCopiesMade, maskReadsDone, maskTableWrites,
    maskTicks;

inline const char* mask_comp(int c) {
    static const char* const kNames[] = {"x", "y", "z", "w"};
    return c >= 0 && c < 4 ? kNames[c] : "?";
}
inline std::shared_ptr<const MaskInfo> per_eye_masks(ID3D12PipelineState* game) {
    std::shared_ptr<const MaskInfo> m;
    AcquireSRWLockShared(&perEyeLock);
    if (const auto it = perEyes.find(game);
        it != perEyes.end() && it->second->twin && it->second->twin->pso.load(std::memory_order_acquire))
        m = it->second->twin->masks;
    ReleaseSRWLockShared(&perEyeLock);
    return m;
}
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
};
extern MaskCap mcap;
void masks_reset_for(ID3D12Device* d);
bool mask_setup();
void mask_capture(List* l, ListState& s, const MaskInfo& m);
constexpr uint32_t kAoFollow = 4, kAoFrames = 8, kAoCopySlots = 32, kAoCopyBytes = 256, kAoStampAt = 128, kAoCodes = 32,
                   kAoIndices = 4, kAoCounts = 16;
extern std::mutex aoLinesLock;
extern std::deque<std::string> aoLines;
inline void ao_log(const std::string& line) {
    log_line(line.c_str());
    std::lock_guard<std::mutex> lock(aoLinesLock);
    aoLines.push_back(line);
    if (aoLines.size() > 64) aoLines.pop_front();
}

inline const char* list_type_name(D3D12_COMMAND_LIST_TYPE t) {
    return t == D3D12_COMMAND_LIST_TYPE_DIRECT    ? "direct"
           : t == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute"
           : t == D3D12_COMMAND_LIST_TYPE_BUNDLE  ? "bundle"
                                                  : "other";
}
std::string ao_texture_text(const ViewRec& rec);

// What a dispatch binds through its root signature: root descriptors (their addresses), root constants, and each table's
// descriptors as recorded (a bindless range named by where it starts). uavSig: its UAVs (resource and size), each
// dispatch's (text false: the signature only).
struct AoBinds {
    std::string text;
    uint64_t uavSig = 14695981039346656037ull;
};
AoBinds ao_binds(const ListState& s, const AoPipe* pipe, bool text);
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
    bool trace = false;  // (mv12_aa_trace) a traced pass's root CBV, its parameter `param`: rows 0-3
    uint32_t param = 0;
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
extern std::mutex aoCapLock;
extern AoCap aoCaps[2];
bool ao_record(List* l, ListState& s, int capAt, const AoCopy& k, uint64_t f);
const char* ao_copy(List* l, ListState& s, const AoPipe& pipe);

}  // namespace impl
}  // namespace simqvfr::mv12
