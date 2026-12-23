// Frame generation 2x, the layer's side (src/layer/framegen/): the kept frame, the warp's and the slot's state, and the
// helpers its parts share. The objects are defined in state.cpp, each helper in the part it came with.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "xr.h"
#include "layer/framegen.h"
#include "layer/framegen_d3d12.h"
#include "layer/framegen_warp.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace framegen_impl {

extern std::atomic<int> copyBeforeReleaseIni;
extern std::atomic<bool> copyBeforeRelease;

int64_t fg_qpc_ns();

// The frame the game's xrEndFrame submitted, deep-copied: its layers, each projection's views, and for each
// projection view the image it showed (copied into the layer's own chain at the slot between).
struct KeptFrame {
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    std::vector<std::unique_ptr<std::byte[]>> storage;  // each layer's struct
    std::vector<std::vector<XrCompositionLayerProjectionView>> views;
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    struct Source {
        size_t layer = 0;  // index in `layers`
        uint32_t view = 0;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> image;
        int64_t format = 0;
        XrSwapchainSubImage original{};
        // The extrapolation (a composed eye with this frame's vectors): its geometry, the eye's vectors and depth.
        bool warp = false;
        WarpGeometry geometry;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion, depth;
        unsigned texW = 0, texH = 0;  // the vectors' textures (half the render each way with DLSS off)
        float depthTerms[2] = {};
        // Where the generated eye goes: the native eye's size at most (the runtime scales it to the eye's FOV).
        int32_t dstW = 0, dstH = 0;
        bool depthReversed = true;  // the vectors' depth: 1 near (the depth terms' sign)
        // The focus view's own vectors inside its box (null: the outer view's there too): its vectors and depth, their
        // textures' size, their scale to the output's pixels, the focus view's tangents in its own frame, the eye's frame
        // -> the focus view's turn, the feather.
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> focusMotion, focusDepth;
        unsigned focusTexW = 0, focusTexH = 0;
        float focusScale[2] = {}, focusTan[4] = {}, focusRotation[9] = {}, focusFeather = 0;
        float jitter[4] = {};  // the outer view's jitter (x, y), the focus view's, in their texels (DLSS on)
        float orientation[4] = {0, 0, 0, 1};  // the eye's (its projection view's pose), for the colour check
        float position[3] = {};               // and its position (the head's move to the slot)
        bool headed = false;  // warped to the slot's predicted pose (FramegenWarpSettings::head): submitted with it
        // The game's vectors with the head's own motion in them (FramegenView::headRemoved false): its part taken out
        // before the push (framegen_warp.h WarpHead), the outer view's and the focus view's; the focus view's render size.
        WarpHead head, focusHead;
        // The same with the two frames' poses swapped (framegen_head_removal 6, and the head removal check's variant).
        WarpHead headSwapped, focusHeadSwapped;
        float focusVecW = 0, focusVecH = 0;
        // The game's UI mask (ComposedEyes::uiMask: 1 - coverage, laid out as the views' atlas) and this eye's outer and
        // focus view in it; null: none (the UI warped as the world behind it).
        Microsoft::WRL::ComPtr<ID3D11Texture2D> uiMask;
        float uiOuter[4] = {}, uiFocus[4] = {};
        // The reactive masks (FramegenView::reactive: particles kept where frame N drew them), the outer view's and the
        // focus view's (null: none; the focus box then reads the outer view's).
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> reactive, focusReactive;
        // The glass inputs (FramegenView::glassOpaque / glassComposed: the scene before and after its translucent layers),
        // the outer view's and the focus view's (null: none; the focus box then reads the outer view's).
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> glassOpaque, glassComposed, focusGlassOpaque, focusGlassComposed;
        // Native D3D12 warp (framegen_d3d12_native_active): raw D3D12 resources + declared resting states.
        Microsoft::WRL::ComPtr<ID3D12Resource> image12;
        Microsoft::WRL::ComPtr<ID3D12Resource> motion12, depth12, focusMotion12, focusDepth12;
        Microsoft::WRL::ComPtr<ID3D12Resource> reactive12, focusReactive12;
        Microsoft::WRL::ComPtr<ID3D12Resource> glassOpaque12, glassComposed12, focusGlassOpaque12, focusGlassComposed12;
        int motionState = 0, depthState = 0, focusMotionState = 0, focusDepthState = 0;
        int reactiveState = 0, focusReactiveState = 0, glassState = 0, focusGlassState = 0;
        float frameTimeMs = 0;  // mod-supplied simulation delta (ms) that produced `motion` (0: not supplied)
        bool inPlace = false;  // warped into the output chain's next image (no copy of the layer's own)
    };
    std::vector<Source> sources;
    bool interpHeld = false;          // Picture Perfect: real N held in native D3D12 history while N-0.5 was submitted
    std::vector<XrSwapchain> chains;  // every swapchain the frame shows (dropped if one of them goes)
    std::vector<XrSpace> spaces;      // every space its layers are in (dropped if one of them goes)
};

// The runtime's xrWaitFrame for the slot between, on a thread of the layer's (started once the game's xrBeginFrame
// returned, joined in its next xrWaitFrame). No lock held across the runtime's wait.
class EarlyWait {
public:
    ~EarlyWait() {
        if (thread_.joinable())
            thread_.detach();  // a DLL's globals go under the loader lock: stop() joins it
    }
    void start(XrSession session) {
        std::lock_guard guard(mutex_);
        if (!thread_.joinable()) {
            quit_ = false;
            thread_ = std::thread([this] { run(); });
        }
        session_ = session;
        requested_ = true;
        done_ = false;
        cv_.notify_all();
    }
    XrResult join(XrFrameState& state, int64_t& returnedNs) {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return done_; });
        done_ = false;
        state = state_;
        returnedNs = returnedNs_;
        return result_;
    }
    void stop() {
        {
            std::lock_guard guard(mutex_);
            quit_ = true;
            cv_.notify_all();
        }
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id())
            thread_.join();
    }

private:
    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            cv_.wait(lock, [this] { return quit_ || requested_; });
            if (requested_) {
                requested_ = false;
                const XrSession session = session_;
                lock.unlock();
                XrFrameState s{XR_TYPE_FRAME_STATE};
                XrFrameWaitInfo info{XR_TYPE_FRAME_WAIT_INFO};
                const XrResult r = next.WaitFrame(session, &info, &s);
                const int64_t now = fg_qpc_ns();
                lock.lock();
                state_ = s;
                result_ = r;
                returnedNs_ = now;
                done_ = true;
                cv_.notify_all();
                continue;
            }
            if (quit_)
                return;
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread thread_;
    XrSession session_ = XR_NULL_HANDLE;
    bool quit_ = false, requested_ = false, done_ = false;
    XrFrameState state_{XR_TYPE_FRAME_STATE};
    XrResult result_ = XR_SUCCESS;
    int64_t returnedNs_ = 0;
};

// A swapchain of the layer's own per format, the kept views side by side in it.
struct OwnChain {
    int64_t format = 0;
    XrSwapchain chain = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> images;
    uint32_t width = 0, height = 0;
    PendingImage pending;
    int smallSlots = 0;  // slots in a row whose views needed less than 60% of it
    int idleSlots = 0;   // slots in a row it wasn't used (the eyes warped in place): let go of after kIdleSlots
};

struct Retired {
    XrSwapchain chain = XR_NULL_HANDLE;
    int frames = 0;  // generated frames left before it goes
};

// D3D11 timestamps around GPU work (a slot's copies; a real frame from the game's xrBeginFrame to past its
// xrEndFrame), read a few frames later without waiting.
struct GpuTiming {
    static constexpr int kRing = 4;
    Microsoft::WRL::ComPtr<ID3D11Query> disjoint[kRing], begin[kRing], end[kRing];
    bool issued[kRing] = {};
    int next = 0;
    int open = -1;  // a slot begun, not yet ended (the real frame's)
    bool failed = false;
    double sumMs = 0, lastMs = 0;
    uint64_t count = 0;
};

extern FramegenWarpSettings warpSettings;  // framegen_configure (launch)

extern std::atomic<bool> sweepTrimsOff;
extern std::atomic<bool> menuOff;
bool trim_on(bool iniSwitch);

// The slot's GPU cost by part (framegen: cost lines): D3D11 timestamps between its parts, read back a few slots later
// without waiting. A slot's marks each close the part before them (cost_mark).
enum CostPart { kCostSetup, kCostPush, kCostWarp, kCostLuma, kCostCapture, kCostCounts, kCostRelease, kCostParts };
constexpr const char* kCostPartNames[kCostParts] = {
    "setup (the inputs' and the output's D3D11On12 acquire, state, counters zeroed)",
    "push maps (outer and focus, per eye)",
    "warp (the main pass over each eye's output)",
    "luma (the colour check's half-size luma, once per real frame)",
    "capture (framegen_capture's images)",
    "counters' copy",
    "release (D3D11On12's release before the flush; with framegen_trim_flush on, outside the timed span)"};
struct CostTimer {
    static constexpr int kRing = 4, kMarks = 32;
    struct Set {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint, stamp[kMarks];
        int part[kMarks] = {};  // the part each mark closes (its first: the start)
        int marks = 0;
        bool issued = false;
    } sets[kRing];
    int next = 0, open = -1;
    bool failed = false;
    double sumMs[kCostParts] = {};
    double totalMs = 0;
    uint64_t slots = 0;
    ID3D11DeviceContext* context = nullptr;  // the open set's
    ID3D11Device* device = nullptr;
};
extern CostTimer cost;

std::string reactive_mode_text(int bits, float threshold);
extern std::atomic<int> modReactiveBits;
int reactive_bits();
std::string reactive_mode_text();
const char* glass_mode_text(int mode);

struct WarpPass {
    bool tried = false, ready = false;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps, pushPs, lumaPs, copyPs, diagPs, distPs, interpPs;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants, counts;
    // The push maps (push_ps), at their vectors' size: 0-1 the eyes' outer views, 2-3 their focus views.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> push[4];
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> pushRtv[4];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> pushSrv[4];
    unsigned pushW[4] = {}, pushH[4] = {};
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> countsUav;
    static constexpr int kReads = 8;
    Microsoft::WRL::ComPtr<ID3D11Buffer> read[kReads];
    bool pending[kReads] = {};
    uint64_t readSeq[kReads] = {};  // the ring's slot each read belongs to (Framegen::ringCount when it was made)
    // The glitch capture (FramegenWarpSettings::capture): an array of snapSlots x 2 slices (the generated eyes, frame
    // N's), both eyes side by side in each, a sixteenth of the eye each way; as many slots as kSnapBudgetBytes holds.
    unsigned snapSlots = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> snaps;
    std::vector<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>> snapRtvs;
    unsigned snapW = 0, snapH = 0;  // one eye's part
    DXGI_FORMAT snapFormat = DXGI_FORMAT_UNKNOWN;
    bool snapFailed = false;
    std::vector<uint64_t> snapSeq;  // the ring's slot each snap slot holds (UINT64_MAX: none yet)
    // Its full-resolution crops (kWarpCrop*): kWarpCropSlots x 2 slices (generated, frame N), both eyes side by side, the
    // ring's slot each holds, and where in the eye (uv) each eye's crop was taken.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> crops;
    std::vector<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>> cropRtvs;
    DXGI_FORMAT cropFormat = DXGI_FORMAT_UNKNOWN;
    bool cropFailed = false;
    uint64_t cropSeq[kWarpCropSlots] = {};
    float cropPart[kWarpCropSlots][2][4] = {};
    // The crops' diagnostic images (framegen_capture): per crop slot kWarpDiagImages slices (the game's vectors,
    // head_vector, the push, the path map), at half the crop's size each way, both eyes side by side, RGBA8; the ring's
    // slot each holds.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> diags;
    std::vector<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>> diagRtvs;
    bool diagFailed = false, diagLegendLogged = false;
    uint64_t diagSeq[kWarpCropSlots] = {};
    // The head removal check (framegen: head removal check): per view (0-1 the eyes' outer views, 2-3 their focus views)
    // one frame a stats window, its vectors and depth copied whole into staging textures in the slot, read back a few
    // slots on without waiting, with what its head_vector was made from.
    struct HeadProbe {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> vec, depth;
        DXGI_FORMAT vecFormat = DXGI_FORMAT_UNKNOWN, depthFormat = DXGI_FORMAT_UNKNOWN;
        unsigned w = 0, h = 0;
        WarpHead head, swapped;
        float tan[4] = {};
        float vecW = 0, vecH = 0, jx = 0, jy = 0, t0 = 0, t1 = 0;
        bool reversed = true;
        float turnDeg = 0, moveMm = 0;
        int mode = 1;  // framegen_head_removal when it was taken
        bool pending = false, done = false;
        int tries = 0;
        uint64_t still = 0;  // frames this window passed over: the head (nearly) still between the two real frames
    };
    HeadProbe headProbe[4];
    // The hotkey's last press: the ring's count then and the slot it showed (the next press looks only at slots after
    // it: the dump itself stalls the game's thread, and that long frame was every later press's "worst" in framegen4).
    uint64_t dumpRingCount = 0, dumpWorst = UINT64_MAX;
    int64_t dumpAtNs = 0;
    int next = 0;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler;
    // Since the last stats line: views warped, views copied instead (no vectors this frame), counted pixels.
    uint64_t warped = 0, unwarped = 0, sampled = 0, suppressed = 0, moved = 0, edges = 0, held = 0;
    uint64_t focusEdges = 0, focusSampled = 0;  // of the counted pixels and their edges, those in the focus box
    uint64_t checked = 0;  // of the warped, with the real frame before's luma (the colour check on)
    uint64_t uiMasked = 0, uiHeld = 0;  // of the warped, with the game's UI mask; counted pixels kept for the UI
    // Of the warped, with a reactive mask (and with the focus view's own); counted pixels held as reactive, in the box.
    uint64_t reactiveEyes = 0, focusReactiveEyes = 0, reactiveHeld = 0, focusReactiveHeld = 0;
    bool reactiveSeen = false;  // a mask came this session: its line every window from then on
    // The mask's bytes over the counted pixels with a mask (the warp's counts 14-15 and its histogram): [0] outside the
    // focus box, [1] in it; the counted pixels, and each nonzero byte's.
    uint64_t maskCounted[2] = {};
    // The glass mask over the counted pixels (the warp's kWarpGlass* counters, [outside the focus box, in it] pairs), and
    // the eyes warped with its inputs (with the focus view's own).
    uint64_t glass[8] = {};
    uint64_t glassEyes = 0, focusGlassEyes = 0;
    bool glassSeen = false;  // inputs came this session: its line every window from then on
    uint64_t maskHist[2][256] = {};
    // The reactive mask's read-back (its nonzero share and its bytes, per eye): the first, then one each stats window
    // (done cleared at the window's end); a staging copy, read without waiting.
    struct ReactiveProbe {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        unsigned w = 0, h = 0;
        bool pending = false, done = false;
        int tries = 0;
        int reads = 0;  // read back so far this session
    };
    ReactiveProbe reactiveProbe[2];
    // The colour check's memory: per eye, two real frames' composed eye's luma at half size (frame N's, kept by
    // luma_ps after its first warp, and the one before it), each with its display time and the eye's orientation.
    struct Luma {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        unsigned w = 0, h = 0;
        XrTime time = 0;
        float orientation[4] = {0, 0, 0, 1};
    };
    Luma luma[2][2];
    uint64_t inPlace = 0;  // of the warped, drawn into the output chain itself
    unsigned countEvery = 16;  // the counted pixels: one in this many (the last slot's: framegen_trim_counts 256)
    // Of the views pushed, with the head's own motion taken out of their vectors; and those whose vectors carry it but
    // the frame before's pose wasn't kept (pushed with it in).
    uint64_t headTakenOut = 0, headLeftIn = 0;
    uint64_t focusWarped = 0;  // of the warped, with the focus view's own vectors in its box
    double fractionSum = 0, fractionMin = 1, fractionMax = 0;  // the push's fraction of the vectors (warp_fraction)
    uint64_t fractions = 0;
    // Views of the textures it reads and draws into (frame N's composed eye, the chain's next image), kept: made per eye
    // per slot before. A few kept, the oldest let go (each holds its texture).
    struct CachedView {
        ID3D11Texture2D* texture = nullptr;
        int64_t format = 0;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        uint64_t used = 0;
    };
    static constexpr size_t kCachedViews = 8;
    std::vector<CachedView> views;
    uint64_t viewClock = 0;
    // D3D11 Picture Perfect (bidirectional interpolation) history: ping-pong colour textures (N-1 and N, so N can be
    // copied off the swapchain image before overwriting the unconsumed output image with N-0.5) + quarter-res linear
    // distance per eye, guarded by an 82% DXGI VRAM headroom check.
    struct InterpHist {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> color[2];
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> colorSrv[2];
        int cur = 0;  // index of the latest real frame N (1 - cur holds N-1)
        unsigned colorW = 0, colorH = 0;
        DXGI_FORMAT colorFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT colorViewFmt = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> dist[2];
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> distRtv[2];
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> distSrv[2];
        unsigned distW[2] = {}, distH[2] = {};
        XrTime realTime = 0;
        float orientation[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
        bool valid = false;
        Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
        bool adapter3Checked = false;
        int vramCooldown = 0;
        bool vramTripped = false;
        bool loggedActive = false;
        bool loggedSkip = false;
    } interp;
};

// WarpConstants is defined in layer/framegen_warp.h (shared by D3D11 and native D3D12).

struct Framegen {
    std::mutex mutex;  // the game's thread only, in practice; held against xrDestroySwapchain from elsewhere
    FramegenPacer pacer{fg_qpc_ns};
    KeptFrame candidate;  // made in views4_submit, kept once the runtime took it
    bool candidateReady = false;
    KeptFrame kept;
    std::vector<OwnChain> own;
    std::vector<Retired> retired;
    GpuTiming gpu;       // the slots between's copies
    GpuTiming frameGpu;  // the real frames (the game's xrBeginFrame to past its xrEndFrame)
    WarpPass warp;
    EarlyWait early;
    int missesLogged = 0;  // the first kMissesLogged misses logged in detail
    bool armed = false;  // as the game's last xrWaitFrame found it (framegen_began starts the early wait then)
    std::atomic<DWORD> endThread{0};
    XrTime realTime = 0, previousRealTime = 0;  // the last two real frames' display times (the vectors' span)
    // The generated slot's predicted eye poses (FramegenWarpSettings::head), located at its display time in the kept
    // frame's projection space; and how far the head turned and moved from frame N's, summed for the stats line.
    // The game's own frame starts (its xrBeginFrame, ns): frame N's and N-1's, plus a 5-frame median (gameFraction).
    int64_t beginNs = 0, previousBeginNs = 0;
    WarpIntervalMedian beginIntervals;
    bool frameTimeSourceLogged = false;
    // Automatic 2x: its decision, and what it's fed: when the game's xrWaitFrame last returned to it, its last xrEndFrame,
    // the runtime's refresh period.
    FramegenAutomatic automatic;
    int64_t lastRealEndNs = 0, runtimePeriodNs = 0, autoLogNs = 0;
    int64_t dumpPressNs = 0;     // the frame capture hotkey's last dump (fg_qpc_ns), for the stall lines
    // Set on the game's waiting thread (framegen_game_waited), read on its ending thread (split threads: another one):
    // how long its last xrWaitFrame held it (one thread's CPU need: the interval less this); when that wait returned;
    // the waiting thread's own work before it (from the wait before's return to its call; framegen_cpu_need).
    std::atomic<int64_t> gameWaitHoldNs{0}, gameWaitReturnNs{0}, waitWorkNs{0};
    // Automatic 2x's lines: the GPU's busy share last read (%, -1 none), the last frame's CPU parts (ms; split threads:
    // the waiting thread's and the ending thread's work), the CPU need it was fed.
    double autoGpuBusy = -1, autoWaitWorkMs = 0, autoRenderWorkMs = 0, autoCpuMs = 0;
    bool autoSplitLogged = false;
    double realAfterWakeMs = 0;  // frame N's xrEndFrame back after its slot's wake-up (SlotRecord::realAfterWakeMs)
    // Late-frame covers since the stats line: how many, their fractions, and whether the next real frame then came in
    // the slot right after (on time again) or later.
    bool cover = false;
    XrTime coverAt = 0;
    uint64_t coverSlots = 0, coverThenOnTime = 0, coverThenLate = 0;
    double coverFractionSum = 0;
    // The diagnostic ring (framegen_dump on the frame capture hotkey): the last kRing slots between, and the slots logged
    // on their own for an odd fraction or head turn.
    struct SlotRecord {
        int64_t atMs = 0;           // the layer's clock when it went out
        bool missed = false;        // a missed slot (nothing generated) rather than a generated one
        bool cover = false;         // a late-frame cover
        XrTime slot = 0, real = 0, previousReal = 0;  // display times: the slot's, frame N's, N-1's
        int64_t gameIntervalNs = 0;  // the game's frame start N-1 -> N
        float fraction = 0, displayFraction = 0;  // used, and the display times' (for comparison)
        float turnDeg = 0, moveMm = 0;            // the head's motion to the slot (the larger eye's)
        int eyes = 0, focusOwn = 0, uiMask = 0, colourCheck = 0, headed = 0, reactive = 0;  // eyes warped and with each
        double slotGpuMs = 0;       // the last slot's copy and warp GPU (as read back)
        // How much it changed frame N's image (counted pixels, every 16th: both eyes), read back a few slots on; -1 not
        // read (the readback ring was full).
        int64_t sampled = -1, changedOuter = 0, changedFocus = 0;
        // Submitted against shown (OpenXR reports no presentation: what the timing says). How long after its slot's
        // wake-up the runtime got the generated frame's xrEndFrame back, and frame N's (ms; the runtime's usual lead is
        // what a wake-up is: lead 0, not known); the runtime's next slot after this one, in periods past it (1: the next
        // refresh, so this frame was in time for its own; 2 or more: a refresh skipped right after it; 0 not known).
        double afterWakeMs = 0, realAfterWakeMs = 0;
        double nextPeriods = 0;
        // The swapchain images: the one the generated eyes went into and frame N's (the output chain's indices, -1 not
        // there); the counted pixels' luma sums (x255) of what went out and of frame N where it stood: a repeated or
        // wrong image shows as a sum off its neighbours' or equal to the slot before's.
        int genIndex = -1, frameIndex = -1;
        uint64_t genSum = 0, frameSum = 0;
    };
    static constexpr int kRing = 160;  // about 2 s at 72 Hz
    SlotRecord ring[kRing];
    int ringNext = 0;
    uint64_t ringCount = 0;
    int oddLogged = 0;
    SlotRecord current;  // the slot being made (warp_draw fills its per-eye parts)
    XrPosef slotPose[2]{};
    bool slotPoseValid = false;
    bool headLocateLogged = false;
    double headTurnSum = 0, headMoveSum = 0, headTurnMax = 0;
    uint64_t headSlots = 0;
    // The performance overlay's counts (framegen_osd): real and generated frames the runtime took, the slots' display
    // period (ns) and the copy and warp's GPU time per slot, smoothed. Read on the overlay's thread.
    std::atomic<uint64_t> osdReal{0}, osdGenerated{0};
    std::atomic<int64_t> osdPeriodNs{0};
    std::atomic<double> osdSlotGpuMs{-1};
    float fraction = kWarpFraction;             // this slot's (end_generated)
    FramegenBlock shown = FramegenBlock::Off;
    uint64_t slotsSinceLog = 0;
    uint64_t copied = 0, copyFallbacks = 0;  // projection views copied, and shown from their own chains instead
    int64_t copyNs = 0;                      // the CPU's part of the copies (acquire, copy, release)
    uint64_t copySlots = 0;
    bool loggedFirst = false;
    bool threadsLogged = false;  // which threads wait and end the game's frames, said once
    // Each eye's view as the last real frame submitted it (its display time, pose, outer view's tangents, focus view's
    // tangents and turn): the frame before's, for taking the head's own motion out of the next frame's vectors (WarpHead).
    struct EyeRecord {
        XrTime time = 0;
        float orientation[4] = {0, 0, 0, 1}, position[3] = {};
        float outerTan[4] = {};
        bool focus = false;
        float focusTan[4] = {}, focusRotation[9] = {};
    };
    EyeRecord eyeRecord[2];
    bool headLogged = false;
    // Split threads (framegen.h FramegenThreads::Split): the game's xrWaitFrame held on splitCv (with fg.mutex) until
    // the ending thread made the slot owed; whether framegen_wait last chose that path; the game's threads (waiting,
    // beginning; endThread above); the session (the ending thread's runtime calls); the first slots and let-gos logged
    // in detail; the last generated slot's display time (the ring's nextPeriods from the game's own wait after it).
    std::condition_variable_any splitCv;
    bool split = false;
    std::atomic<DWORD> waitThread{0}, beginThread{0};
    XrSession session = XR_NULL_HANDLE;
    bool splitLogged = false, splitCoverLogged = false, splitBeginLogged = false;
    int splitSlotsLogged = 0, splitLetGoLogged = 0;
    XrTime splitGeneratedTime = 0;
    // Stalled real frames (the game's xrEndFrame to xrEndFrame over kStallPeriods refreshes): the first kStallsLogged a
    // stats window in detail (a window: log_stats, or kStallWindowNs when it doesn't run), then counted (the stats line).
    // The last slot between made on the ending thread, for them.
    int stallsLogged = 0, stallsWindowLogged = 0;
    int64_t stallWindowNs = 0;
    uint64_t stalls = 0, stallsSession = 0;
    double stallMaxMs = 0;
    struct LastSlot {
        bool known = false;
        FramegenPacer::Kind kind = FramegenPacer::Kind::Real;
        int64_t lateNs = 0, beginNs = 0, endNs = 0;
        double periodsAhead = 0;
    } lastSlot;
    // framegen_sweep=1 (a test): frame generation off and on and the glass hold stepped through warp_sweep_step's
    // settings, from the first stats window with eyes warped (framegen_sweep_poll on the frame thread; under the mutex
    // but the atomics).
    struct Sweep {
        bool on = false;
        int kind = 0;                       // framegen_sweep's (kWarpSweepTrims, kWarpSweepGlass, kWarpSweepAutomatic)
        int64_t stepNs = 60'000'000'000;   // framegen_sweep_seconds
        std::atomic<bool> armed = false;    // a stats window with eyes warped (log_stats)
        std::atomic<bool> off = false;      // this step's frame generation off (framegen_wait: FramegenBlock::SweepOff)
        int64_t startNs = 0, stepStartNs = 0;
        int steps = kWarpSweepSteps;        // its kind's (warp_sweep_steps)
        int step = 0;                       // 0 not started; 1-steps; steps + 1 done
        bool captured = false;              // this step's automatic capture taken
        int iniHeadRemoval = 1;             // the ini's three keys as last read (an edit while sweeping: logged once)
        bool iniSoftBlend = true, iniLogged = false;
        int iniGlassMode = 1;
        bool iniAutomatic = false;          // Automatic 2x's three keys as last read (kWarpSweepAutomatic holds them)
        int iniAutoBelow = 95, iniAutoHeadroom = 25;
        unsigned labelSeq = 0;              // the headset notice's label (framegen_sweep_label), bumped each step
        std::wstring labelTitle, labelLine;
    } sweep;
};
extern Framegen fg;

// A real frame more than this many refreshes after the one before (the game's xrEndFrames): a stall, its own line.
constexpr int64_t kStallPeriods = 4;
extern std::atomic<int64_t> iniAppliedNs;
struct StallSample {
    bool on = false;
    double intervalMs = 0, periods = 0;  // the game's xrEndFrame N-1 -> N
    double byStartsMs = -1, byDisplayMs = -1;  // its xrBeginFrames N-1 -> N; the display times (-1 not known)
    double waitMs = 0, cpuMs = 0;  // the game's last xrWaitFrame's hold, and the interval less it (its CPU outside it)
    double frameGpuMs = 0, slotGpuMs = 0;  // the last real frame's GPU and the last slot's copy and warp, as read back
    Framegen::LastSlot before;  // the slot between before it (made on the ending thread)
    bool vram = false;
    double vramUsed = 0, vramBudget = 0, vramSystem = 0, vramAgoMs = 0;
    // Our own work in that interval: the frame capture hotkey's dump (its ring and images, on the game's thread), the
    // ini worker's re-read applied (its live settings, some under fg.mutex).
    bool dump = false, ini = false;
};

// The game's xrWaitFrame held at most this long for its slot between (split threads): past it the game's xrEndFrame
// isn't coming in step (a load, a stall, or an engine that ends after its next wait), so the game waits on its own.
constexpr int64_t kSplitHoldLimitMs = 150;

// gpu_cost.cpp
void cost_begin(ID3D11Device* device, ID3D11DeviceContext* context);
void cost_mark(CostPart part);
void cost_end();
int gpu_timing_start(GpuTiming& g, ID3D11Device* device, ID3D11DeviceContext* context);
void gpu_timing_end(GpuTiming& g, ID3D11DeviceContext* context, int i);

// keep.cpp
ID3D11Device* session_device();
OwnChain* own_chain(XrSession session, int64_t format, uint32_t w, uint32_t h);

// warp_d3d11.cpp
bool warp_ready(ID3D11Device* device);
void warp_counts_read(ID3D11DeviceContext* context);
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cached_srv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format);
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> cached_rtv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format);
bool push_map(ID3D11Device* device, int slot, unsigned w, unsigned h);
void draw_push(ID3D11DeviceContext* context, int slot, const WarpConstants& c, ID3D11ShaderResourceView* vectors,
               ID3D11ShaderResourceView* depth);
bool warp_draw(ID3D11Device* device, ID3D11DeviceContext* context, const KeptFrame::Source& s, ID3D11Texture2D* target,
               int64_t format, int32_t x, int32_t y);

// captures.cpp
void diag_slot(ID3D11Device* device, ID3D11DeviceContext* context, const KeptFrame::Source& s, const WarpConstants& c,
               const WarpConstants* focusC, ID3D11ShaderResourceView* const (&in)[13]);
void snap_slot(ID3D11Device* device, ID3D11DeviceContext* context, const KeptFrame::Source& s, const WarpConstants& c,
               ID3D11ShaderResourceView* frameN, ID3D11Texture2D* target, int64_t format, int32_t x, int32_t y);

// probes.cpp
void reactive_probe(ID3D11Device* device, ID3D11DeviceContext* context, int e, ID3D11ShaderResourceView* srv);
void reactive_probe_read(ID3D11DeviceContext* context);
void head_probe(ID3D11Device* device, ID3D11DeviceContext* context, int view, ID3D11ShaderResourceView* vectors,
                ID3D11ShaderResourceView* depth, const WarpHead& head, const WarpHead& swapped, const float (&tan)[4],
                float vecW, float vecH, float jx, float jy, const KeptFrame::Source& s);
void head_probe_read(ID3D11DeviceContext* context);

// native_d3d12.cpp
bool build_native_d3d12_eyes(KeptFrame& k, XrTime thisRealTime, XrTime prevRealTime, float fraction, bool forInterp,
                             std::vector<KeptFrame::Source*>& inPlace, XrSwapchain& outChain,
                             std::vector<NativeD3D12WarpEye>& eyes);
void copy_kept_native_d3d12();

// interp_d3d11.cpp
void d3d11_interp_reset();
bool d3d11_interp_present(KeptFrame& k, XrTime displayTime);
bool d3d11_present_held(KeptFrame& k);

// slot.cpp
void log_slot(const char* why, const Framegen::SlotRecord& r);
void ring_add(const Framegen::SlotRecord& r);
XrResult end_generated(XrSession session, XrTime displayTime);

// stats.cpp
void log_stats();
void log_miss(const FramegenPacer::Waited& w);
void log_stall(const StallSample& s, bool slotTried, bool slotRan, const FramegenPacer::Waited& w);

// framegen.cpp
std::string auto_thresholds_text(double periodMs);
void set_automatic(bool automatic, int belowPercent, int headroomPercent);

}  // namespace framegen_impl

// Outside framegen_impl as before (external linkage), shared by live.cpp, sweep.cpp and framegen.cpp.
void reactive_legend_log();
const char* soft_blend_text(bool on);
bool sweep_holds_ini(int headRemoval, bool softBlend, int glassMode);

}  // namespace simqvfr::layer
