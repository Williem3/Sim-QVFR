// The clean streaming mirror (layer/mirror.h): the final-image tap on the game's side, and the mirror's own thread
// (device, window, Spout2 feed). Every log line starts "mirror:", so `findstr "mirror:"` on a session log shows its
// whole story: what it found, what it made, what failed and why, and every 30 s how it kept up.
// This header: what its parts (game_side.cpp, wrappers.cpp, mirror_thread.cpp) share; the objects live in shared.cpp.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "quad/mirror_crop.h"
#include "quad/mirror_focus.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace mirror_impl {

using Microsoft::WRL::ComPtr;

// Shared texture slots: copies waiting for their frame's xrEndFrame (frame generation: two threads' at once), the one
// the mirror is reading, and one to write.
constexpr uint32_t kSlots = 4;
constexpr int64_t kStatsMs = 30000;      // the periodic "kept up" lines

// ---- what the wrapped calls learn ----

struct ChainInfo {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // the view format the swapchain was made with
    uint32_t width = 0, height = 0, samples = 1, arraySize = 1, mips = 1;
    uint64_t usage = 0;
    uint32_t acquired = UINT32_MAX;            // the image index last acquired
    uint32_t released = UINT32_MAX;            // the image index last released (what an xrEndFrame shows)
    std::vector<void*> images;                 // ID3D11Texture2D* or ID3D12Resource*, the runtime's
    bool enumerated = false;
    bool focus = false;  // the layer's focus_layer chain (mirror_focus_chain): its quads are the focus, not a helmet's
};

// Where an eye's final image sat the last time a chain was submitted with it (the first projection layer the runtime
// got). With frame generation the eye alternates between chains (the layer's output for real frames, frame gen's own
// chain for the generated ones), each with its own rectangle, so each chain keeps its own.
struct EyeSub {
    XrRect2Di rect{};
    uint32_t arrayIndex = 0;
    XrFovf fov{};
    XrQuaternionf orientation[2]{};  // both eyes' (the crop's centre: the head's forward)
    uint64_t lastFrame = 0;          // the xrEndFrame (mirrorEndFrames) that last submitted this chain for the eye
};

struct Real {  // the runtime's functions the wrappers call
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
};
extern Real real;

// The focus layer (focus_layer=1: a second projection layer, focus_layer=2: a quad per eye) over the wanted eye's base,
// where it sat the last time a chain was submitted with it: its whole submitted rect is copied at the chain's release.
enum class FocusKind { Projection, Quad };
struct FocusSub {
    XrRect2Di rect{};
    uint32_t arrayIndex = 0;
    FocusKind kind = FocusKind::Projection;
    uint64_t lastFrame = 0;  // as EyeSub::lastFrame
};

extern std::mutex chainsMutex;  // chains, eyeSubs, focusSubs, focusPresent
extern std::map<XrSwapchain, ChainInfo> chains;
extern std::map<XrSwapchain, EyeSub> eyeSubs[2];
// the wanted eye's focus chains (frame generation: real and generated)
extern std::map<XrSwapchain, FocusSub> focusSubs;
extern uint64_t mirrorEndFrames;  // xrEndFrame calls with a projection layer (under chainsMutex)

// Read by the game's threads on every release: whether a copy is wanted at all (the mirror is on and has an output).
extern std::atomic<bool> wanted;
extern std::atomic<int> eyeWanted, fovWanted;
extern std::atomic<bool> relogCrop;  // the next copy logs its crop (the source moved, or the session began)

// ---- shared between the game's side and the mirror thread ----

struct Published {  // under pubMutex
    uint32_t generation = 0;             // bumped whenever the slots are made again
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, viewFormat = DXGI_FORMAT_UNKNOWN;
    HANDLE slots[kSlots]{};
    HANDLE written = nullptr;            // the game's fence: value n = frame n submitted (its slot: `latest`)
    HANDLE readFence = nullptr;          // the mirror's fence (it makes it): value n = done reading frame n
    uint32_t readGeneration = 0;
    LUID adapter{};
    bool adapterKnown = false;
    const char* api = "none";
    // The focus slots (a pool of their own, made only once a focus layer is seen): grow-only as the base's.
    uint32_t focusGeneration = 0;
    uint32_t focusWidth = 0, focusHeight = 0;
    DXGI_FORMAT focusFormat = DXGI_FORMAT_UNKNOWN, focusViewFormat = DXGI_FORMAT_UNKNOWN;
    HANDLE focusSlots[kSlots]{};
};
extern std::mutex pubMutex;
extern Published pub;
// The newest frame submitted: its fence value << 8 | its slot.
extern std::atomic<uint64_t> latest;
// the crop each slot holds: width << 16 | height (the slots may be larger)
extern std::atomic<uint32_t> slotSize[kSlots];
extern HANDLE frameEvent;  // set after each frame published
// The slot generation the mirror couldn't open on its device (0: none), base and focus: the game side then makes them
// once more in the other kind of format (typed <-> typeless, game_make_slots), and gives up after that.
extern std::atomic<uint32_t> slotsOpenFailed, focusOpenFailed;

// What the frame in base slot i stacks over it (written at its xrEndFrame before the fence signal, every frame: a frame
// without a focus layer has hasFocus false, so a focus slot from before is never drawn). Geometry in the base eye's
// view (quad/mirror_focus.h); the mirror's psf reads it as constants.
struct FrameMeta {
    uint64_t value = 0;  // the frame (fence value) it describes
    bool hasFocus = false;
    FocusKind kind = FocusKind::Projection;
    uint32_t focusSlot = 0, focusGeneration = 0;
    uint32_t focusW = 0, focusH = 0;  // the focus view's submitted rect, copied whole into its slot's top left
    int blend = 0;                    // mirror_blend_mode
    MirrorTan crop;                   // the mirror crop's tangent box in the base eye
    float rotation[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // base eye -> focus view (Projection)
    MirrorTan focusTan;                               // the focus view's tangents (Projection)
    MirrorQuadInEye quad;                             // the quad in the base eye (Quad)
};
extern std::mutex metaMutex;
extern FrameMeta meta[kSlots];

// ---- the game's side ----

enum class Api { None, D3D11, D3D12 };

struct GameSide {  // under gameMutex (the game's release calls; session create and destroy)
    Api api = Api::None;
    ComPtr<ID3D11Device5> d11;
    ComPtr<ID3D11DeviceContext4> ctx;
    ComPtr<ID3D12Device> d12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocators[kSlots];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> copyFence;  // the layer's own: when a slot's allocator is free again
    uint64_t copyValue = 0, slotCopyValue[kSlots]{};
    // the slots
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, viewFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> t11[kSlots];
    ComPtr<ID3D12Resource> t12[kSlots];
    HANDLE handles[kSlots]{};
    ComPtr<ID3D11Fence> f11;
    ComPtr<ID3D12Fence> f12;
    HANDLE fenceHandle = nullptr;
    uint64_t value = 0;            // the last value signalled (frames published)
    uint64_t slotValue[kSlots]{};  // the frame each slot holds (0: none, or a copy not submitted)
    uint32_t nextSlot = 0;
    struct Pending {  // a copy made at a release, published at the xrEndFrame that submits that image
        uint32_t slot = 0, index = 0, arrayIndex = 0;
        XrRect2Di rect{};
        MirrorBox box{};   // the crop copied (base copies), in the rect
        MirrorFov fov{};   // the FOV it was cut for
    };
    std::map<XrSwapchain, Pending> pending;
    // The focus slots: the focus view's whole submitted rect per frame, paired with the base's at xrEndFrame.
    struct Focus {
        uint32_t width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, viewFormat = DXGI_FORMAT_UNKNOWN;
        ComPtr<ID3D11Texture2D> t11[kSlots];
        ComPtr<ID3D12Resource> t12[kSlots];
        HANDLE handles[kSlots]{};
        ComPtr<ID3D12CommandAllocator> allocators[kSlots];
        uint64_t slotCopyValue[kSlots]{};
        uint64_t slotValue[kSlots]{};  // the frame each holds (0: none, or a copy not attached)
        uint32_t nextSlot = 0;
        std::map<XrSwapchain, Pending> pending;
        uint32_t generation = 0, remakes = 0;
        bool broken = false, msaaLogged = false, flipped = false;
        uint64_t copies = 0, missed = 0;  // stats since the last line
    } focus;
    // the mirror's read fence, opened here
    uint32_t readGeneration = 0;
    ComPtr<ID3D11Fence> read11;
    ComPtr<ID3D12Fence> read12;
    bool broken = false;  // a creation failed: no more copies this session (logged once)
    uint32_t remakes = 0;  // slot creations this session (game_make_slots' guard)
    uint32_t generation = 0;  // pub.generation of the slots made
    // The mirror couldn't open the slots in the kind of format tried first (D3D12: typed, D3D11: typeless): the other
    // kind first now (once).
    bool flipped = false;
    bool msaaLogged = false, cropLogged = false;
    // stats since the last line
    uint64_t copies = 0, published = 0, dropped = 0, noSlot = 0;
    int64_t cpuTicks = 0, cpuMaxTicks = 0, statsAt = 0;
};
extern std::mutex gameMutex;
extern GameSide game;

// ---- the mirror thread ----

struct MirrorThread {
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    bool stop = false;
};
extern MirrorThread mt;

double ms_of(int64_t ticks);
void close_handle(HANDLE& h);

// What xrEndFrame submitted over the wanted eye's base (mirror_end_frame), for game_publish to pair with the base.
struct FocusSubmit {
    FocusKind kind = FocusKind::Projection;
    XrSwapchain chain = XR_NULL_HANDLE;
    uint32_t released = UINT32_MAX, arrayIndex = 0;
    XrRect2Di rect{};
    XrCompositionLayerFlags flags = 0;
    XrPosef basePose{}, pose{};  // the base eye's view pose; the focus view's (Projection) or the quad's (Quad)
    XrFovf fov{};                // the focus view's (Projection)
    XrExtent2Df size{};          // the quad's (Quad)
};

// At xrEndFrame, before the runtime gets it: the wanted eye's image is in `chain`, image `released`, at `rect`. If the
// copy made at its release is of that image and place, the frame is published: the shared fence signalled on the
// game's queue (after the copy) and the mirror woken. Every real and every generated frame that reaches the headset is
// published this way, in order; none is shown twice or skipped by the tap itself.
enum class Publish { Done, NoCopy, Mismatch, Off };
//
// `focus` (null: the frame has no focus layer): the focus copy made at its release is attached if it is of the image and
// place submitted (its metadata written for the base slot before the fence signal), else the frame goes out with the
// periphery only, counted as focus missed. Every published frame writes its slot's metadata, so a frame without a focus
// layer never shows a focus slot from before.
Publish game_publish(XrSwapchain chain, uint32_t released, const XrRect2Di& rect, uint32_t arrayIndex, bool last,
                     const FocusSubmit* focus = nullptr);

// game_side.cpp: the game's side the wrappers call.
void game_release_slots();
bool game_start(const XrBaseInStructure* binding);
void game_copy(XrSwapchain chain, uint32_t index);
void game_release_focus_slots();
void game_copy_focus(XrSwapchain chain, uint32_t index);
bool game_focus_ready(XrSwapchain chain, uint32_t released, const XrRect2Di& rect, uint32_t arrayIndex);
bool game_is_d3d11();

// mirror_thread.cpp: the mirror thread (mirror_session_created starts it).
void mirror_thread_main();

}  // namespace mirror_impl

}  // namespace simqvfr::layer
