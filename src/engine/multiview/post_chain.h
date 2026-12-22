// What other files use from post_chain.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/draws.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"

namespace simqvfr::mv12 {
namespace impl {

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
enum Transient { kTrRing, kTrVeilState, kTrThreads, kTrVeilMade, kTrHand, kTrComp, kTransients };
constexpr const char* kTransientNames[kTransients] = {
    "heap tail full",       "veil state unknown",        "numthreads unknown",
    "veil texture refused", "hand-back texture refused", "focus textures not ready for the final pass"};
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
    std::atomic<uint64_t> sceneEpoch{0};  // the focus texture set the scene copy was last taken from (0: slice 1)
    std::mutex sceneLock;
    ComPtr<ID3D12Resource> sceneTex;  // (under sceneLock)
    D3D12_RESOURCE_DESC sceneMade{};  // (under sceneLock)
    // Focus quality: focus AA's output at the output's size (2 x outW by outH, the scene copy's format), the final pass's
    // colour in the deferred redraw (under sceneLock); its bytes in the focus memory figure.
    ComPtr<ID3D12Resource> upTex;
    D3D12_RESOURCE_DESC upMade{};
    std::atomic<uint64_t> upBytes{0};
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
extern Post post;
constexpr uint64_t kCheckFrames =
    120;  // a check's readback not back after these frames: dropped, the next one recorded
constexpr D3D12_RESOURCE_STATES kSceneRest =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
extern std::atomic<uint32_t> sourceHoldMs;
inline bool post_fallback() {
    return post.from.load(std::memory_order_relaxed) == static_cast<int>(FocusFrom::kDebugFallback);
}
constexpr uint64_t kProbeEvery = 900;  // frames between slice probes (one at the first doubled dispatch)

inline bool post_blocked() {
    return post.block.load(std::memory_order_relaxed) != 0;
}
extern std::atomic<ID3D12Resource*> msaaDepthRoom;
void scene_copy(List* l, ListState& s, ID3D12Resource* target);
extern std::atomic<bool> upSceneForTests;
extern std::atomic<bool> upGameForTests;
extern thread_local int deferredUpDone;
extern std::atomic<uint64_t> upPublished, upHeldGame, upHeld[kUpHolds];
extern std::atomic<uint64_t> upLastPubMs, upLongestMs;
inline void up_hold(UpHold why) {
    upHeld[why].fetch_add(1, std::memory_order_relaxed);
}
extern std::mutex upLookLock;
extern UpFallback upFallback;
extern std::atomic<uint64_t> upCurrent;
extern std::atomic<bool> upHoldForeverForTests;
UpLook up_look_now(bool below, bool both);
extern std::atomic<uint64_t> upFinalSkipped;
extern std::atomic<bool> upGameFinalForTests, upCaptureSkipForTests;
ID3D12Resource* up_texture(const Geometry& g, ID3D12Resource* scene, const char*& why);
extern std::atomic<ID3D12Resource*> aaRoleRoom[3];
struct RoleCopy {
    ComPtr<ID3D12Resource> tex;
    D3D12_RESOURCE_DESC made{};
    ID3D12Resource* room = nullptr;
    uint64_t frame = 0;            // frames when copied
    const void* writer = nullptr;  // the pipeline that last drew into it (the vectors': its velocity encoding)
    uint64_t epoch = 0;            // the focus texture set it was copied from (0: slice 1)
};
extern std::mutex roleLock;
extern RoleCopy roleCopy[3];
bool state_in_list(const ListState& s, ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES& out);  // (below)
// Detailed logs (SIM_QVFR_LOG_LEVEL=debug) only, once: whether the depth texture the game hands its upscaler holds the
// scene depth's values (a copy, the same Z convention): the left eye's centre texel of each (slice 0, mip 0), read
// back and logged ("focus aa: depth check: ...").
DXGI_FORMAT aa_typed(DXGI_FORMAT f);                                  // (below)
extern thread_local ID3D12GraphicsCommandList* deferredRecording;
struct DepthCheck {
    std::mutex lock;
    ComPtr<ID3D12Resource> eye, readback;
    int stage = 0;  // 0 not started, 1 the scene depth's slice 0 copied, 2 both texels copied, 3 logged
    uint64_t frame = 0;
    ID3D12Resource* gameDepth = nullptr;
};
extern DepthCheck depthCheck;
void depth_check_compare(ID3D12Resource* gameDepth);  // (in our deferred list, below)
void depth_check_log();
extern std::atomic<bool> finalRoomsOnly;
extern std::atomic<bool> tailOff;
extern std::atomic<bool> msaaFocusOff;
extern std::atomic<unsigned long long> msaaResolveCs;
extern std::atomic<int> msaaPathNow;
// (b)'s textures and state: our output and history (atlas-size, the game's output's format, the focus views at their
// places, at rest in kSceneRest), our depth (slice 1's sample 0), our constants ring (a buffer: COMMON outside our
// use in each list, explicit barriers each way), the game's output our last run stood in for and its frame, each
// eye's history (focus_aa's reset rule) and boxes (remap_rows' clip rows: this frame's and last frame's).
struct MsaaFocus {
    std::mutex lock;
    ComPtr<ID3D12Resource> out, hist, depth, cb;
    D3D12_RESOURCE_DESC made{};
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> patch, depthCopy;
    bool tried = false;
    uint64_t frame = 0;
    bool remade = true;
    uint32_t samples = 0, slot = 0, resetBits = 0;
    FocusAaHistory histories[2];
    float cur[2][4] = {}, was[2][4] = {};
    std::atomic<ID3D12Resource*> gameOut{nullptr};
    std::atomic<uint64_t> outFrame{0};
    std::atomic<uint64_t> runs{0}, refused{0};
    std::string why;  // (under lock) the last refusal, for the path line
};
extern MsaaFocus msaaF;
const char* final_scene(ID3D12Resource* const* reads, const DXGI_FORMAT* formats, uint32_t n, ID3D12Resource*& tex,
                        ID3D12Resource*& scene, ID3D12Resource*& input, const char* who = "final pass");

std::string describe_read(ID3D12Resource* r, uint32_t where);  // (below)

}  // namespace impl
}  // namespace simqvfr::mv12
