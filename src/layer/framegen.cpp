// Frame generation 2x (layer/framegen.h): the layer's side. What the game's xrEndFrame submitted is kept
// (framegen_keep, views4_submit); the runtime's wait for the slot after starts on the layer's worker once the game's
// xrBeginFrame returned (framegen_began); at the game's next xrWaitFrame the slot between is filled with the kept
// frame (framegen_wait, layerWaitFrame): each projection view's image into a swapchain of the layer's own, the
// composed eyes extrapolated half a game frame on along the game's vectors (layer/framegen_warp.h, kWarpShader), the
// other views copied, the other layers (helmet, overlay, menu quads) submitted again as they were.
// Split threads (ACE's D3D12 composition, a game that waits on one thread and ends on another): the slot between is
// made in framegen_real_ended on the ending thread instead, the game's next xrWaitFrame held in framegen_wait until it
// went out (fg.splitCv). The same design as the plain-eyes split threads (feature/framegen-plain-eyes, 6ae77eed).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "engine/context_hooks.h"
#include "probe/d3d11_capture.h"
#include "engine/d3d11_state.h"
#include "engine/framegen_wanted.h"
#include "games/adapter.h"
#include "log.h"
#include "xr.h"
#include "layer/framegen.h"
#include "layer/framegen_d3d12.h"
#include "probe/gpu_load.h"
#include "quad/qvfr_settings.h"
#include "layer/framegen_warp.h"
#include "layer/frame_latency.h"
#include "layer/layer.h"

namespace simqvfr::layer {

namespace {

// [experiment] framegen_copy_before_release (framegen_configure): -1 unset (on for a runtime that shares released
// images), 0 / 1 forced. The decision, at xrCreateSession (framegen_copy_for_runtime).
std::atomic<int> copyBeforeReleaseIni = -1;
std::atomic<bool> copyBeforeRelease = false;

int64_t fg_qpc_ns() {
    static const double nsPerTick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e9 / static_cast<double>(f.QuadPart);
    }();
    return static_cast<int64_t>(static_cast<double>(qpc_now()) * nsPerTick);
}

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

FramegenWarpSettings warpSettings;  // framegen_configure (launch)

// framegen_sweep=1's step with every trim off (FramegenWarpSettings::trimCounts and the rest; the sweep's A/B).
std::atomic<bool> sweepTrimsOff{false};
// Turned off live: [experiment] framegen=0 re-read while a session launched with it on runs (the headset menu's Mode
// Off, the launcher's switch): FramegenBlock::MenuOff at the game's next xrWaitFrame, the same live disarm as the
// sweep's off step; on again live when it reads 1.
std::atomic<bool> menuOff{false};
// A trim in effect now: the D3D12 backend's (ACE's), its ini switch on, not the sweep's untrimmed step.
bool trim_on(bool iniSwitch) {
    return iniSwitch && framegen_d3d12_active() && !sweepTrimsOff.load(std::memory_order_relaxed);
}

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
} cost;

void cost_read(ID3D11DeviceContext* context) {
    for (CostTimer::Set& s : cost.sets) {
        if (!s.issued)
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        if (context->GetData(s.disjoint.Get(), &d, sizeof(d), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            continue;
        UINT64 t[CostTimer::kMarks] = {};
        bool all = true;
        for (int i = 0; i < s.marks && all; ++i)
            all = context->GetData(s.stamp[i].Get(), &t[i], sizeof(t[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!all)
            continue;
        s.issued = false;
        if (d.Disjoint || !d.Frequency || s.marks < 2)
            continue;
        const double toMs = 1000.0 / static_cast<double>(d.Frequency);
        for (int i = 1; i < s.marks; ++i)
            if (t[i] >= t[i - 1])
                cost.sumMs[s.part[i]] += static_cast<double>(t[i] - t[i - 1]) * toMs;
        if (t[s.marks - 1] >= t[0])
            cost.totalMs += static_cast<double>(t[s.marks - 1] - t[0]) * toMs;
        ++cost.slots;
    }
}

// The slot's first mark (its start), on `context`. Nothing timed when the ring's next set is still in flight.
void cost_begin(ID3D11Device* device, ID3D11DeviceContext* context) {
    cost.open = -1;
    if (cost.failed)
        return;
    cost_read(context);
    CostTimer::Set& s = cost.sets[cost.next];
    if (s.issued)
        return;
    if (!s.disjoint) {
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, t{D3D11_QUERY_TIMESTAMP, 0};
        bool ok = SUCCEEDED(device->CreateQuery(&q, &s.disjoint));
        for (int i = 0; i < CostTimer::kMarks && ok; ++i)
            ok = SUCCEEDED(device->CreateQuery(&t, &s.stamp[i]));
        if (!ok) {
            cost.failed = true;
            log_line("framegen: cost: the timestamp queries couldn't be made: no cost lines");
            return;
        }
    }
    cost.open = cost.next;
    cost.next = (cost.next + 1) % CostTimer::kRing;
    cost.context = context;
    cost.device = device;
    context->Begin(s.disjoint.Get());
    s.marks = 0;
    context->End(s.stamp[s.marks].Get());
    s.part[s.marks++] = kCostSetup;
}

// The GPU work since the mark before counted as `part`.
void cost_mark(CostPart part) {
    if (cost.open < 0)
        return;
    CostTimer::Set& s = cost.sets[cost.open];
    if (s.marks >= CostTimer::kMarks)
        return;
    cost.context->End(s.stamp[s.marks].Get());
    s.part[s.marks++] = part;
}

void cost_end() {
    if (cost.open < 0)
        return;
    CostTimer::Set& s = cost.sets[cost.open];
    cost.context->End(s.disjoint.Get());
    s.issued = true;
    cost.open = -1;
}

// How the reactive mask holds frame N's pixel (FramegenWarpSettings::reactiveBits), for the log.
std::string reactive_mode_text(int bits, float threshold) {
    char t[160];
    if (bits == kWarpReactiveThresholdMode)
        std::snprintf(t, sizeof(t), "by the game's mask's value over %.2f (framegen_reactive_bits=threshold: "
                      "framegen_reactive_threshold)", threshold);
    else if (bits == 0)
        std::snprintf(t, sizeof(t), "never (framegen_reactive_bits 0: the mask off, nothing held)");
    else
        std::snprintf(t, sizeof(t), "held fully where the mask's byte has one of the bits 0x%02x (framegen_reactive_bits; "
                      "the threshold not used)", bits);
    return t;
}
// The game's mod's default reactive bits (FramegenView::reactiveBits, 0 none said), as its last view handed over had it.
std::atomic<int> modReactiveBits{0};
// The reactive bits the warp runs (framegen_warp.h warp_reactive_bits_effective): the ini's, else the mod's, else off.
int reactive_bits() {
    return warp_reactive_bits_effective(warpSettings.reactiveBits, modReactiveBits.load(std::memory_order_relaxed));
}
const char* reactive_bits_source() {
    return warpSettings.reactiveBits != kWarpReactiveBitsUnset ? "the ini's framegen_reactive_bits"
           : modReactiveBits.load(std::memory_order_relaxed) ? "the game's mod's default (framegen_reactive_bits not set)"
                                                              : "the core's default, off (framegen_reactive_bits not set, "
                                                                "the game's mod says none)";
}
std::string reactive_mode_text() {
    return reactive_mode_text(reactive_bits(), warpSettings.reactiveThreshold) + "; from " + reactive_bits_source();
}

// framegen_glass_mode, for the log.
const char* glass_mode_text(int mode) {
    return mode == 0   ? "warped as everything else (the mask counted, nothing held)"
           : mode == 1 ? "held at frame N where over the threshold"
                       : "two layers asked for: NOT made yet, run as 1 (held at frame N where over the threshold)";
}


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
} fg;

// A real frame more than this many refreshes after the one before (the game's xrEndFrames): a stall, its own line.
constexpr int64_t kStallPeriods = 4;
// Per stats window (trim2: 20 a session were all used in loading, so the hitches on track went unnamed).
constexpr int kStallsLogged = 5;
constexpr int64_t kStallWindowNs = 15'000'000'000;
// The ini worker's last re-read applied (fg_qpc_ns; framegen_note_ini_applied), for the stall lines.
std::atomic<int64_t> iniAppliedNs{0};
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
constexpr int kSplitSlotsLogged = 5, kSplitLetGoLogged = 10;


size_t layer_size(XrStructureType type) {
    switch (type) {
    case XR_TYPE_COMPOSITION_LAYER_PROJECTION: return sizeof(XrCompositionLayerProjection);
    case XR_TYPE_COMPOSITION_LAYER_QUAD: return sizeof(XrCompositionLayerQuad);
    case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR: return sizeof(XrCompositionLayerCylinderKHR);
    case XR_TYPE_COMPOSITION_LAYER_CUBE_KHR: return sizeof(XrCompositionLayerCubeKHR);
    case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR: return sizeof(XrCompositionLayerEquirect2KHR);
    default: return 0;
    }
}

static_assert(offsetof(XrCompositionLayerProjection, space) == offsetof(XrCompositionLayerQuad, space) &&
                  offsetof(XrCompositionLayerCylinderKHR, space) == offsetof(XrCompositionLayerQuad, space) &&
                  offsetof(XrCompositionLayerCubeKHR, space) == offsetof(XrCompositionLayerQuad, space) &&
                  offsetof(XrCompositionLayerEquirect2KHR, space) == offsetof(XrCompositionLayerQuad, space),
              "every layer type copied keeps its space at one offset");

// The swapchains a non-projection layer shows (for dropping the kept frame when one of them goes).
void layer_chains(const XrCompositionLayerBaseHeader* layer, std::vector<XrSwapchain>& out) {
    switch (layer->type) {
    case XR_TYPE_COMPOSITION_LAYER_QUAD:
        out.push_back(reinterpret_cast<const XrCompositionLayerQuad*>(layer)->subImage.swapchain);
        break;
    case XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR:
        out.push_back(reinterpret_cast<const XrCompositionLayerCylinderKHR*>(layer)->subImage.swapchain);
        break;
    case XR_TYPE_COMPOSITION_LAYER_CUBE_KHR:
        out.push_back(reinterpret_cast<const XrCompositionLayerCubeKHR*>(layer)->swapchain);
        break;
    case XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR:
        out.push_back(reinterpret_cast<const XrCompositionLayerEquirect2KHR*>(layer)->subImage.swapchain);
        break;
    default: break;
    }
}

// Automatic 2x: whether the game holds the full rate now, so no frame is generated (FramegenAutomatic's decision, made
// once a real frame in framegen_real_ended); framegen_block then idles the pacing (FramegenBlock::AutomaticIdle). Fixed
// 2x: never. The game's thread only.
bool framegen_automatic_idle() {
    return warpSettings.automatic && fg.automatic.mode() == FramegenAutomatic::Mode::Full;
}

// The head's own motion between the real frame before and this one for eye `v` (its view `view`, composed as `eyes`):
// from the frame before's record (kept when it was submitted, `displayTime` then), which this frame's replaces. False:
// no record of the frame before (the first frame, or one that failed between).
bool head_motion(const XrCompositionLayerProjectionView& view, uint32_t v, const ComposedEyes& eyes, XrTime displayTime,
                 Framegen::EyeRecord& before) {
    Framegen::EyeRecord& r = fg.eyeRecord[v];
    const bool known = r.time > 0 && r.time == fg.realTime;  // the vectors' span: the last real frame the runtime took
    before = r;
    r = Framegen::EyeRecord{};
    r.time = displayTime;
    r.orientation[0] = view.pose.orientation.x, r.orientation[1] = view.pose.orientation.y;
    r.orientation[2] = view.pose.orientation.z, r.orientation[3] = view.pose.orientation.w;
    r.position[0] = view.pose.position.x, r.position[1] = view.pose.position.y, r.position[2] = view.pose.position.z;
    std::memcpy(r.outerTan, eyes.outerTan[v], sizeof(r.outerTan));
    r.focus = eyes.focus;
    std::memcpy(r.focusTan, eyes.focusTan[v], sizeof(r.focusTan));
    std::memcpy(r.focusRotation, eyes.rotation[v], sizeof(r.focusRotation));
    return known;
}

// The head's motion for one view of eye record `now` against `before` (the focus view's: `focus`).
WarpHead head_of(const Framegen::EyeRecord& now, const Framegen::EyeRecord& before, bool focus) {
    float mc[9], mp[9];
    warp_view_frame(now.orientation, focus ? now.focusRotation : nullptr, mc);
    warp_view_frame(before.orientation, focus ? before.focusRotation : nullptr, mp);
    return warp_head(mc, now.position, mp, before.position, focus ? before.focusTan : before.outerTan);
}

// A composed eye of this frame with this frame's vectors: its extrapolation's inputs (Source::warp). Else copied.
void warp_source(const XrCompositionLayerProjectionView& view, uint32_t v, KeptFrame::Source& s, XrTime displayTime) {
    if (warpSettings.mode == FramegenMode::Copy || v > 1)
        return;
    ComposedEyes eyes;
    games::FramegenView fv;  // the game's mod's (adapter.h framegen_view)
    const bool native12 = framegen_d3d12_native_active();
    // A D3D12 game's, wrapped (framegen_d3d12.h): its vectors, depth and reactive mask (D3D11On12 path only).
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion12, depth12, reactive12, glassOpaque12, glassComposed12;
    if (!game ||
        !(v4d3d11_composed_eyes(view.subImage.swapchain, eyes) || framegen_d3d12_composed_eyes(view.subImage.swapchain, eyes)) ||
        !game->framegen_view(static_cast<int>(v), fv) || !fv.fresh || !fv.width || !fv.height ||
        (native12 && !fv.motion12) ||
        (!native12 && fv.motion12 &&
         !framegen_d3d12_inputs(static_cast<int>(v), fv, motion12, depth12, &reactive12, &glassOpaque12, &glassComposed12))) {
        if (game && v < 2) {  // the eye's pose kept whatever the vectors (the next frame's frame before)
            ComposedEyes composed;
            Framegen::EyeRecord unused;
            if (v4d3d11_composed_eyes(view.subImage.swapchain, composed) ||
                framegen_d3d12_composed_eyes(view.subImage.swapchain, composed))
                head_motion(view, v, composed, displayTime, unused);
        }
        return;
    }
    Framegen::EyeRecord before;
    const bool beforeKnown = head_motion(view, v, eyes, displayTime, before);
    const Framegen::EyeRecord& now = fg.eyeRecord[v];
    const auto& outer = eyes.outerTan;
    WarpGeometry& g = s.geometry;
    fov_tangents_of(view.fov, g.outTan);
    std::memcpy(g.outerTan, outer[v], sizeof(g.outerTan));
    g.outW = static_cast<float>(view.subImage.imageRect.extent.width);
    g.outH = static_cast<float>(view.subImage.imageRect.extent.height);
    g.vecW = static_cast<float>(fv.viewWidth ? fv.viewWidth : fv.width);    // the vectors' pixels
    g.vecH = static_cast<float>(fv.viewHeight ? fv.viewHeight : fv.height);
    s.texW = fv.width;
    s.texH = fv.height;
    {  // drawn at the native eye's size at most: the output's density above it isn't the warp's to keep
        uint32_t nativeW, nativeH;
        {
            std::lock_guard guard(quad.mutex);
            nativeW = quad.nativeW;
            nativeH = quad.nativeH;
        }
        const XrExtent2Di e = view.subImage.imageRect.extent;
        s.dstW = nativeW ? std::min(e.width, static_cast<int32_t>(nativeW)) : e.width;
        s.dstH = nativeH ? std::min(e.height, static_cast<int32_t>(nativeH)) : e.height;
    }
    if (!(g.outTan[1] > g.outTan[0]) || !(g.outTan[2] > g.outTan[3]) || !(g.outerTan[1] > g.outerTan[0]) ||
        !(g.outerTan[2] > g.outerTan[3]))
        return;
    s.motion = fv.motion;
    s.depth = fv.depth;
    s.reactive = fv.reactive;
    if (native12) {
        s.motion12 = fv.motion12;
        s.depth12 = fv.depth12;
        s.motionState = fv.motionState;
        s.depthState = fv.depthState;
        s.reactive12 = fv.reactive12;
        s.reactiveState = fv.reactiveState;
        s.glassOpaque12 = fv.glassOpaque12;
        s.glassComposed12 = fv.glassComposed12;
        s.glassState = fv.glassState;
    }
    if (fv.reactive || (native12 && fv.reactive12)) {  // the mod's default bits with its mask (said once it changes)
        if (const int was = modReactiveBits.exchange(fv.reactiveBits, std::memory_order_relaxed); was != fv.reactiveBits)
            logf("framegen: the game's mod's reactive mask default: %d (0x%02x; 0 none said, -1 the threshold); frame N's "
                 "own pixel %s",
                 fv.reactiveBits, fv.reactiveBits > 0 ? fv.reactiveBits : 0, reactive_mode_text().c_str());
    }
    if (fv.glassOpaque && fv.glassComposed) {
        s.glassOpaque = fv.glassOpaque;
        s.glassComposed = fv.glassComposed;
    }
    s.depthTerms[0] = static_cast<float>(fv.depthTerms[0]);
    s.depthTerms[1] = static_cast<float>(fv.depthTerms[1]);
    s.depthReversed = fv.depthTerms[1] > 0;  // depth = t0 + t1 / distance: falls with distance (1 near) where t1 > 0
    if (!fv.headRemoved) {  // the game's vectors carry the head's own motion: taken out before the push
        if (beforeKnown) {
            s.head = head_of(now, before, false);
            s.headSwapped = head_of(before, now, false);
        }
        ++(beforeKnown ? fg.warp.headTakenOut : fg.warp.headLeftIn);
        if (!fg.headLogged) {
            fg.headLogged = true;
            log_line("framegen: the game's vectors carry the head's own motion (its mod says so): the warp takes a "
                     "head-only reprojection out of them (the turn everywhere, the move by each texel's depth), from the "
                     "two real frames' eye poses and tangents");
        }
    }
    s.jitter[0] = fv.jitter[0];
    s.jitter[1] = fv.jitter[1];
    s.frameTimeMs = fv.frameTimeMs;
    s.orientation[0] = view.pose.orientation.x, s.orientation[1] = view.pose.orientation.y;
    s.orientation[2] = view.pose.orientation.z, s.orientation[3] = view.pose.orientation.w;
    s.position[0] = view.pose.position.x, s.position[1] = view.pose.position.y, s.position[2] = view.pose.position.z;
    if (eyes.uiMask) {
        s.uiMask = eyes.uiMask;
        std::memcpy(s.uiOuter, eyes.outerSource[v], sizeof(s.uiOuter));
        std::memcpy(s.uiFocus, eyes.focusSource[v], sizeof(s.uiFocus));
    }
    s.warp = true;
    // The focus view's own vectors (DLSS's focus slot, or vectors only's), this frame's, with its box in the output.
    games::FramegenView ff;
    const float(&ft)[4] = eyes.focusTan[v];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> focusMotion12, focusDepth12, focusReactive12, focusGlassOpaque12,
        focusGlassComposed12;
    if (eyes.focus && game->framegen_view(2 + static_cast<int>(v), ff) && ff.fresh && ff.width && ff.height &&
        ft[1] > ft[0] && ft[2] > ft[3] &&
        (!native12 || ff.motion12) &&
        (native12 || !ff.motion12 ||
         framegen_d3d12_inputs(2 + static_cast<int>(v), ff, focusMotion12, focusDepth12, &focusReactive12,
                               &focusGlassOpaque12, &focusGlassComposed12))) {
        const float fw = static_cast<float>(ff.viewWidth ? ff.viewWidth : ff.width);
        const float fh = static_cast<float>(ff.viewHeight ? ff.viewHeight : ff.height);
        // Its pixels' tangents (in its own frame; its turn against the eye is small) over the output's pixels'.
        s.focusScale[0] = ((ft[1] - ft[0]) / fw) * (g.outW / (g.outTan[1] - g.outTan[0]));
        s.focusScale[1] = ((ft[2] - ft[3]) / fh) * (g.outH / (g.outTan[2] - g.outTan[3]));
        std::memcpy(s.focusTan, ft, sizeof(s.focusTan));
        std::memcpy(s.focusRotation, eyes.rotation[v], sizeof(s.focusRotation));
        s.focusFeather = eyes.feather;
        s.focusMotion = ff.motion;
        s.focusDepth = ff.depth;
        s.focusReactive = ff.reactive;  // (none: the outer view's mask read in the box)
        if (native12) {
            s.focusMotion12 = ff.motion12;
            s.focusDepth12 = ff.depth12;
            s.focusMotionState = ff.motionState;
            s.focusDepthState = ff.depthState;
            s.focusReactive12 = ff.reactive12;
            s.focusReactiveState = ff.reactiveState;
            s.focusGlassOpaque12 = ff.glassOpaque12;
            s.focusGlassComposed12 = ff.glassComposed12;
            s.focusGlassState = ff.glassState;
        }
        if (ff.glassOpaque && ff.glassComposed) {  // (none: the outer view's glass inputs read in the box)
            s.focusGlassOpaque = ff.glassOpaque;
            s.focusGlassComposed = ff.glassComposed;
        }
        s.focusTexW = ff.width;
        s.focusTexH = ff.height;
        s.focusVecW = fw;
        s.focusVecH = fh;
        if (!ff.headRemoved && beforeKnown && before.focus) {
            s.focusHead = head_of(now, before, true);
            s.focusHeadSwapped = head_of(before, now, true);
        }
        s.jitter[2] = ff.jitter[0];
        s.jitter[3] = ff.jitter[1];
    }
}

// `info` deep-copied into `k`; false: a layer of a type it can't copy (the frame isn't shown again).
bool deep_copy(const XrFrameEndInfo* info, KeptFrame& k) {
    k = KeptFrame{};
    k.info = *info;
    k.info.next = nullptr;
    k.views.reserve(info->layerCount);
    for (uint32_t i = 0; i < info->layerCount; ++i) {
        const XrCompositionLayerBaseHeader* layer = info->layers[i];
        const size_t size = layer ? layer_size(layer->type) : 0;
        if (!size)
            return false;
        auto bytes = std::make_unique<std::byte[]>(size);
        std::memcpy(bytes.get(), layer, size);
        auto* copy = reinterpret_cast<XrCompositionLayerBaseHeader*>(bytes.get());
        copy->next = nullptr;  // chained structures (depth, settings) describe the real frame; not carried
        if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(copy);
            auto& views = k.views.emplace_back(proj->views, proj->views + proj->viewCount);
            for (uint32_t v = 0; v < proj->viewCount; ++v) {
                views[v].next = nullptr;
                k.chains.push_back(views[v].subImage.swapchain);
                KeptFrame::Source s;
                s.layer = i;
                s.view = v;
                s.original = views[v].subImage;
                ID3D11Texture2D* image = nullptr;
                ID3D12Resource* image12 = nullptr;
                if (framegen_d3d12_native_active()) {
                    if (framegen_d3d12_submitted_image12(views[v].subImage.swapchain, &image12, &s.format) && image12) {
                        s.image12 = image12;
                        warp_source(views[v], v, s, info->displayTime);
                        k.sources.push_back(std::move(s));
                    }
                } else if ((v4d3d11_submitted_image(views[v].subImage.swapchain, &image, &s.format) ||
                            framegen_d3d12_submitted_image(views[v].subImage.swapchain, &image, &s.format)) &&
                           image) {
                    s.image = image;
                    warp_source(views[v], v, s, info->displayTime);
                    k.sources.push_back(std::move(s));
                }
            }
            proj->views = views.data();
        } else {
            layer_chains(copy, k.chains);
        }
        // Every composition layer type here has its space right after the base header's fields.
        k.spaces.push_back(reinterpret_cast<const XrCompositionLayerQuad*>(copy)->space);
        k.layers.push_back(copy);
        k.storage.push_back(std::move(bytes));
    }
    k.info.layers = k.layers.data();
    k.info.layerCount = static_cast<uint32_t>(k.layers.size());
    return true;
}

// The device the warp draws on: the session's D3D11 device, or on a D3D12 session the D3D11On12 one
// (framegen_d3d12.h; sessionGraphics.d3d11 stays null there).
ID3D11Device* session_device() {
    if (ID3D11Device* on12 = framegen_d3d12_device())
        return on12;
    std::lock_guard guard(quad.mutex);
    return sessionGraphics.d3d11;
}

// The layer's own chain for `format`, at least `w` x `h`: made at exactly the views' size, made again when they
// outgrow it, and smaller when they have needed less than 60% of it for kShrinkSlots slots in a row (not at every
// live resolution step: each chain is the size of the composed eyes). The old one retired.
constexpr int kShrinkSlots = 900;
OwnChain* own_chain(XrSession session, int64_t format, uint32_t w, uint32_t h) {
    OwnChain* c = nullptr;
    for (OwnChain& o : fg.own)
        if (o.format == format)
            c = &o;
    const bool fits = c && c->chain && c->width >= w && c->height >= h;
    if (fits) {
        const bool undersized = static_cast<uint64_t>(w) * h * 10 < static_cast<uint64_t>(c->width) * c->height * 6;
        c->smallSlots = undersized ? c->smallSlots + 1 : 0;
        if (c->smallSlots < kShrinkSlots || c->pending.acquired)
            return c;
    }
    if (c && c->pending.acquired)
        return nullptr;  // a timed-out image of the old chain still out
    const uint32_t width = w, height = h;
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                      XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    info.format = format;
    info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
    info.width = width;
    info.height = height;
    XrSwapchain chain = XR_NULL_HANDLE;
    XrResult r = next.CreateSwapchain(session, &info, &chain);
    uint32_t count = 0;
    if (XR_SUCCEEDED(r))
        r = next.EnumerateSwapchainImages(chain, 0, &count, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_SUCCEEDED(r) && count)
        r = next.EnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(r) || !count) {
        logf("framegen: its swapchain %ux%u (format %lld) failed (%d); the slots between show the real frame's own images",
             width, height, static_cast<long long>(format), r);
        if (chain)
            next.DestroySwapchain(chain);
        if (fits)
            c->smallSlots = 0;  // the larger one kept
        return fits ? c : nullptr;
    }
    if (!c)
        c = &fg.own.emplace_back();
    if (c->chain)
        fg.retired.push_back({c->chain, 8});  // the runtime may still read its last image for a few frames
    c->format = format;
    c->chain = chain;
    c->width = width;
    c->height = height;
    c->pending = {};
    c->smallSlots = 0;
    c->images.clear();
    for (const auto& image : images)
        c->images.push_back(image.texture);
    logf("framegen: swapchain %p %ux%u (%u images, format %lld, ~%.0f MB at 4 bytes a pixel) for the slots between",
         static_cast<void*>(chain), width, height, count, static_cast<long long>(format),
         4.0 * width * height * count / (1024.0 * 1024.0));
    return c;
}

void gpu_timing_read(GpuTiming& g, ID3D11DeviceContext* context) {
    for (int i = 0; i < GpuTiming::kRing; ++i) {
        if (!g.issued[i])
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        UINT64 t0 = 0, t1 = 0;
        if (context->GetData(g.disjoint[i].Get(), &d, sizeof(d), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context->GetData(g.begin[i].Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context->GetData(g.end[i].Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            continue;
        g.issued[i] = false;
        if (!d.Disjoint && d.Frequency && t1 >= t0) {
            g.lastMs = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(d.Frequency);
            g.sumMs += g.lastMs;
            ++g.count;
        }
    }
}

// The queries of the ring's next slot (made at first use), or -1: none free or none to be had.
int gpu_timing_start(GpuTiming& g, ID3D11Device* device, ID3D11DeviceContext* context) {
    if (g.failed)
        return -1;
    gpu_timing_read(g, context);
    const int i = g.next;
    if (g.issued[i])
        return -1;  // still in flight
    if (!g.disjoint[i]) {
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC t{D3D11_QUERY_TIMESTAMP, 0};
        if (FAILED(device->CreateQuery(&q, &g.disjoint[i])) || FAILED(device->CreateQuery(&t, &g.begin[i])) ||
            FAILED(device->CreateQuery(&t, &g.end[i]))) {
            g.failed = true;
            return -1;
        }
    }
    g.next = (i + 1) % GpuTiming::kRing;
    context->Begin(g.disjoint[i].Get());
    context->End(g.begin[i].Get());
    return i;
}

void gpu_timing_end(GpuTiming& g, ID3D11DeviceContext* context, int i) {
    if (i < 0)
        return;
    context->End(g.end[i].Get());
    context->End(g.disjoint[i].Get());
    g.issued[i] = true;
}

// The warp's shaders and buffers, made at first use. False: not to be had (the views are copied).
bool warp_ready(ID3D11Device* device) {
    WarpPass& w = fg.warp;
    if (w.tried)
        return w.ready;
    w.tried = true;
    Microsoft::WRL::ComPtr<ID3DBlob> vs, ps, pushPs, lumaPs, copyPs, diagPs, errors;
    const auto compile = [&](const char* entry, const char* profile, Microsoft::WRL::ComPtr<ID3DBlob>& code) {
        errors.Reset();
        if (SUCCEEDED(D3DCompile(kWarpShader, sizeof(kWarpShader) - 1, "framegen-warp", nullptr, nullptr, entry, profile, 0,
                                 0, &code, &errors)))
            return true;
        logf("framegen: the warp's shader %s didn't compile: %s", entry,
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return false;
    };
    if (!compile("vs", "vs_5_0", vs) || !compile("ps", "ps_5_0", ps) || !compile("push_ps", "ps_5_0", pushPs) ||
        !compile("luma_ps", "ps_5_0", lumaPs) || !compile("copy_ps", "ps_5_0", copyPs) ||
        !compile("diag_ps", "ps_5_0", diagPs))
        return false;
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(WarpConstants);
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC counts{};
    counts.ByteWidth = kWarpCountsTotal * 4;  // 16 counters (the shader's byte offsets 0-60), the mask's histogram
    counts.Usage = D3D11_USAGE_DEFAULT;
    counts.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    counts.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = kWarpCountsTotal;
    uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    D3D11_BUFFER_DESC staging{};
    staging.ByteWidth = kWarpCountsTotal * 4;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    bool ok = SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &w.vs)) &&
              SUCCEEDED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &w.ps)) &&
              SUCCEEDED(device->CreatePixelShader(pushPs->GetBufferPointer(), pushPs->GetBufferSize(), nullptr, &w.pushPs)) &&
              SUCCEEDED(device->CreatePixelShader(lumaPs->GetBufferPointer(), lumaPs->GetBufferSize(), nullptr, &w.lumaPs)) &&
              SUCCEEDED(device->CreatePixelShader(copyPs->GetBufferPointer(), copyPs->GetBufferSize(), nullptr, &w.copyPs)) &&
              SUCCEEDED(device->CreatePixelShader(diagPs->GetBufferPointer(), diagPs->GetBufferSize(), nullptr, &w.diagPs)) &&
              SUCCEEDED(device->CreateBuffer(&cb, nullptr, &w.constants)) &&
              SUCCEEDED(device->CreateBuffer(&counts, nullptr, &w.counts)) &&
              SUCCEEDED(device->CreateUnorderedAccessView(w.counts.Get(), &uav, &w.countsUav)) &&
              SUCCEEDED(device->CreateSamplerState(&sd, &w.sampler));
    for (int i = 0; i < WarpPass::kReads && ok; ++i)
        ok = SUCCEEDED(device->CreateBuffer(&staging, nullptr, &w.read[i]));
    if (!ok) {
        log_line("framegen: the warp's resources couldn't be made: the slots between are copies");
        return false;
    }
    // Bidirectional interpolation shaders (Picture Perfect): optional — if compilation fails, Lowest Latency still runs.
    {
        Microsoft::WRL::ComPtr<ID3DBlob> distPs, interpPs;
        const auto compile_interp = [&](const char* entry, Microsoft::WRL::ComPtr<ID3DBlob>& code) {
            errors.Reset();
            if (SUCCEEDED(D3DCompile(kInterpShader, sizeof(kInterpShader) - 1, "framegen-interp", nullptr, nullptr, entry,
                                     "ps_5_0", 0, 0, &code, &errors)))
                return true;
            logf("framegen: D3D11 interp shader %s didn't compile: %s", entry,
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
            return false;
        };
        if (compile_interp("dist_ps", distPs) && compile_interp("interp_ps", interpPs)) {
            if (FAILED(device->CreatePixelShader(distPs->GetBufferPointer(), distPs->GetBufferSize(), nullptr, &w.distPs)) ||
                FAILED(device->CreatePixelShader(interpPs->GetBufferPointer(), interpPs->GetBufferSize(), nullptr,
                                                 &w.interpPs))) {
                w.distPs.Reset();
                w.interpPs.Reset();
            }
        }
    }
    w.ready = true;
    const WarpThresholds t = warp_thresholds(warpSettings.suppression);
    logf("framegen: extrapolation ready (half a game frame on along the game's vectors, a push map at the vectors' size, "
         "%d fixed-point steps, still under %.2f px; push at most %d%% of the view's width; suppression %d: unsettled over "
         "%.2f px, or %.1f px apart and %.2fx farther; the colour check from a luma mismatch of %.2f, against the real frame "
         "before at half size; a reactive mask (the game's, e.g. its DLSS bias mask: particles, smoke, spray) keeps frame "
         "N's own pixel %s; debug %d%s)",
         kWarpIterations, kWarpStill, warpSettings.motionLimitPercent, warpSettings.suppression, t.residualPx, t.motionPx, t.depthRatio,
         kWarpColourMismatch, reactive_mode_text().c_str(), warpSettings.debug,
         warpSettings.debug == 1 ? ": tints: green moved, red suppressed, cyan held by the colour check, magenta an edge, "
                                   "yellow held as reactive (and the game's UI mask)"
         : warpSettings.debug == 2 ? ": the push as colour; yellow held as reactive (and the game's UI mask)"
                                   : "");
    return true;
}

void reactive_probe_read(ID3D11DeviceContext* context);
void head_probe_read(ID3D11DeviceContext* context);

// The counts of earlier slots read back without waiting.
void warp_counts_read(ID3D11DeviceContext* context) {
    WarpPass& w = fg.warp;
    for (int i = 0; i < WarpPass::kReads; ++i) {
        if (!w.pending[i])
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (context->Map(w.read[i].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK)
            continue;
        const auto* u = static_cast<const uint32_t*>(m.pData);
        w.sampled += u[0];
        w.suppressed += u[1];
        w.moved += u[2];
        w.edges += u[3];
        w.focusEdges += u[10];
        w.focusSampled += u[11];
        w.held += u[4];
        w.uiHeld += u[5];
        w.reactiveHeld += u[12];
        w.focusReactiveHeld += u[13];
        w.maskCounted[0] += u[14];
        w.maskCounted[1] += u[15];
        for (unsigned g = 0; g < 8; ++g)
            w.glass[g] += u[kWarpGlassOffset + g];
        if (u[14] || u[15])
            for (int b = 0; b < 2; ++b)
                for (int v = 1; v < 256; ++v)
                    w.maskHist[b][v] += u[kWarpHistogramOffset + b * 256 + v];
        if (fg.ringCount - w.readSeq[i] < static_cast<uint64_t>(Framegen::kRing)) {  // still in the ring: its numbers
            Framegen::SlotRecord& r = fg.ring[w.readSeq[i] % Framegen::kRing];
            r.sampled = u[0];
            r.changedOuter = u[6];
            r.changedFocus = u[7];
            r.genSum = u[8];
            r.frameSum = u[9];
        }
        context->Unmap(w.read[i].Get(), 0);
        w.pending[i] = false;
    }
    reactive_probe_read(context);
    head_probe_read(context);
}

// A kept view of `texture` (a shader resource or a render target, in `format`), made at its first use.
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cached_srv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format);
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> cached_rtv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format);

WarpPass::CachedView* cached_view(ID3D11Texture2D* texture, int64_t format) {
    WarpPass& w = fg.warp;
    for (WarpPass::CachedView& v : w.views)
        if (v.texture == texture && v.format == format) {
            v.used = ++w.viewClock;
            return &v;
        }
    if (w.views.size() >= WarpPass::kCachedViews) {
        auto oldest = std::min_element(w.views.begin(), w.views.end(),
                                       [](const auto& a, const auto& b) { return a.used < b.used; });
        w.views.erase(oldest);
    }
    WarpPass::CachedView v;
    v.texture = texture;
    v.format = format;
    v.used = ++w.viewClock;
    w.views.push_back(v);
    return &w.views.back();
}

Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cached_srv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format) {
    WarpPass::CachedView* v = cached_view(texture, format);
    if (!v->srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = static_cast<DXGI_FORMAT>(format);
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(texture, &sv, &v->srv);
    }
    return v->srv;
}

Microsoft::WRL::ComPtr<ID3D11RenderTargetView> cached_rtv(ID3D11Device* device, ID3D11Texture2D* texture, int64_t format) {
    WarpPass::CachedView* v = cached_view(texture, format);
    if (!v->rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = static_cast<DXGI_FORMAT>(format);
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(texture, &rv, &v->rtv);
    }
    return v->rtv;
}

// A push map (push_ps) for view `slot` (0-1 the eyes' outer views, 2-3 their focus views) at w x h: made or made
// again for a new size. False: not to be had.
bool push_map(ID3D11Device* device, int slot, unsigned w, unsigned h) {
    WarpPass& p = fg.warp;
    if (p.push[slot] && p.pushW[slot] == w && p.pushH[slot] == h)
        return true;
    p.push[slot].Reset();
    p.pushRtv[slot].Reset();
    p.pushSrv[slot].Reset();
    D3D11_TEXTURE2D_DESC pd{};
    pd.Width = w, pd.Height = h, pd.MipLevels = pd.ArraySize = 1;
    pd.Format = DXGI_FORMAT_R16G16_FLOAT;
    pd.SampleDesc.Count = 1;
    pd.Usage = D3D11_USAGE_DEFAULT;
    pd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&pd, nullptr, &p.push[slot])) ||
        FAILED(device->CreateRenderTargetView(p.push[slot].Get(), nullptr, &p.pushRtv[slot])) ||
        FAILED(device->CreateShaderResourceView(p.push[slot].Get(), nullptr, &p.pushSrv[slot]))) {
        p.push[slot].Reset();
        return false;
    }
    p.pushW[slot] = w, p.pushH[slot] = h;
    return true;
}

// push_ps for one view: its vectors and depth into its push map (`c` its constants: the scale and the map's size).
void draw_push(ID3D11DeviceContext* context, int slot, const WarpConstants& c, ID3D11ShaderResourceView* vectors,
               ID3D11ShaderResourceView* depth) {
    WarpPass& w = fg.warp;
    context->UpdateSubresource(w.constants.Get(), 0, nullptr, &c, 0, 0);
    const D3D11_VIEWPORT pvp{0, 0, static_cast<float>(w.pushW[slot]), static_cast<float>(w.pushH[slot]), 0, 1};
    context->RSSetViewports(1, &pvp);
    context->OMSetRenderTargets(1, w.pushRtv[slot].GetAddressOf(), nullptr);
    ID3D11ShaderResourceView* vin[3] = {nullptr, vectors, depth};
    context->PSSetShaderResources(0, 3, vin);
    context->PSSetShader(w.pushPs.Get(), nullptr, 0);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none[3] = {};
    context->PSSetShaderResources(0, 3, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
}

// The glitch capture's array for eyes of outW x outH (a sixteenth each way), in `format`: made once (or again for a new
// size).
bool snap_ready(ID3D11Device* device, unsigned outW, unsigned outH, DXGI_FORMAT format) {
    WarpPass& w = fg.warp;
    const unsigned sw = std::max(1u, (outW + 15) / 16), sh = std::max(1u, (outH + 15) / 16);
    if (w.snaps && w.snapW == sw && w.snapH == sh && w.snapFormat == format)
        return true;
    if (w.snapFailed)
        return false;
    w.snaps.Reset();
    w.snapRtvs.clear();
    D3D11_TEXTURE2D_DESC d{};
    const unsigned slots = warp_snap_slots(outW, outH);
    d.Width = 2 * sw, d.Height = sh, d.MipLevels = 1, d.ArraySize = slots * 2;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &w.snaps))) {
        w.snapFailed = true;
        logf("framegen: the glitch capture's images (%ux%u x %u) couldn't be made: numbers only", d.Width, d.Height,
             d.ArraySize);
        return false;
    }
    w.snapRtvs.resize(d.ArraySize);
    w.snapW = sw, w.snapH = sh, w.snapFormat = format, w.snapSlots = slots;
    w.snapSeq.assign(slots, UINT64_MAX);
    logf("framegen: the glitch capture: %u slots' generated eyes and frame N's at %ux%u each (a sixteenth of %ux%u), "
         "%.0f MB", slots, sw, sh, outW, outH, static_cast<double>(d.Width) * d.Height * d.ArraySize * 4 / (1024.0 * 1024.0));
    return true;
}

// copy_ps of `part` (u0, v0, du, dv) of an eye (w x h at (x, y) in `texture`) into slice `slice`'s eye `e`.
void snap_draw(ID3D11Device* device, ID3D11DeviceContext* context, WarpConstants c, ID3D11ShaderResourceView* srv,
               unsigned textureW, unsigned textureH, float x, float y, float w, float h, const float (&part)[4],
               unsigned slice, int e) {
    WarpPass& p = fg.warp;
    if (!p.snapRtvs[slice]) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = p.snapFormat;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        rv.Texture2DArray.FirstArraySlice = slice;
        rv.Texture2DArray.ArraySize = 1;
        if (FAILED(device->CreateRenderTargetView(p.snaps.Get(), &rv, &p.snapRtvs[slice])))
            return;
    }
    c.src[0] = x, c.src[1] = y, c.src[2] = static_cast<float>(textureW), c.src[3] = static_cast<float>(textureH);
    c.size[0] = w, c.size[1] = h;
    c.dst[0] = static_cast<float>(e * static_cast<int>(p.snapW)), c.dst[1] = 0;
    c.dsz[0] = static_cast<float>(p.snapW), c.dsz[1] = static_cast<float>(p.snapH);
    std::memcpy(c.snap, part, sizeof(c.snap));
    context->UpdateSubresource(p.constants.Get(), 0, nullptr, &c, 0, 0);
    const D3D11_VIEWPORT vp{c.dst[0], 0, c.dsz[0], c.dsz[1], 0, 1};
    context->RSSetViewports(1, &vp);
    context->OMSetRenderTargets(1, p.snapRtvs[slice].GetAddressOf(), nullptr);
    context->PSSetShaderResources(0, 1, &srv);
    context->PSSetShader(p.copyPs.Get(), nullptr, 0);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
}

// The glitch capture's full-resolution crops (kWarpCrop*), in `format`: made once (or again for a new format).
bool crop_ready(ID3D11Device* device, DXGI_FORMAT format) {
    WarpPass& w = fg.warp;
    if (w.crops && w.cropFormat == format)
        return true;
    if (w.cropFailed)
        return false;
    w.crops.Reset();
    w.cropRtvs.clear();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 2 * kWarpCropW, d.Height = kWarpCropH, d.MipLevels = 1, d.ArraySize = kWarpCropSlots * 2;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &w.crops))) {
        w.cropFailed = true;
        logf("framegen: the glitch capture's full-resolution crops (%ux%u x %u) couldn't be made: the small images only",
             d.Width, d.Height, d.ArraySize);
        return false;
    }
    w.cropRtvs.resize(d.ArraySize);
    w.cropFormat = format;
    for (uint64_t& q : w.cropSeq)
        q = UINT64_MAX;
    logf("framegen: the glitch capture's full-resolution crops: %ux%u of each eye around the focus box's centre, generated "
         "and frame N, the last %u slots, %.0f MB",
         kWarpCropW, kWarpCropH, kWarpCropSlots,
         static_cast<double>(d.Width) * d.Height * d.ArraySize * 4 / (1024.0 * 1024.0));
    return true;
}

// copy_ps of `part` of an eye (w x h at (x, y) in `texture`) at 1:1 into crop slice `slice`'s eye `e`.
void crop_draw(ID3D11Device* device, ID3D11DeviceContext* context, WarpConstants c, ID3D11ShaderResourceView* srv,
               unsigned textureW, unsigned textureH, float x, float y, float w, float h, const float (&part)[4],
               unsigned slice, int e) {
    WarpPass& p = fg.warp;
    if (!p.cropRtvs[slice]) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = p.cropFormat;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        rv.Texture2DArray.FirstArraySlice = slice;
        rv.Texture2DArray.ArraySize = 1;
        if (FAILED(device->CreateRenderTargetView(p.crops.Get(), &rv, &p.cropRtvs[slice])))
            return;
    }
    c.src[0] = x, c.src[1] = y, c.src[2] = static_cast<float>(textureW), c.src[3] = static_cast<float>(textureH);
    c.size[0] = w, c.size[1] = h;
    // 1:1 with the eye's pixels (a smaller eye's crop fills its own part of the slice)
    const float cw = std::min(static_cast<float>(kWarpCropW), part[2] * w), ch = std::min(static_cast<float>(kWarpCropH), part[3] * h);
    c.dst[0] = static_cast<float>(e * static_cast<int>(kWarpCropW)), c.dst[1] = 0;
    c.dsz[0] = cw, c.dsz[1] = ch;
    std::memcpy(c.snap, part, sizeof(c.snap));
    context->UpdateSubresource(p.constants.Get(), 0, nullptr, &c, 0, 0);
    const D3D11_VIEWPORT vp{c.dst[0], 0, cw, ch, 0, 1};
    context->RSSetViewports(1, &vp);
    context->OMSetRenderTargets(1, p.cropRtvs[slice].GetAddressOf(), nullptr);
    context->PSSetShaderResources(0, 1, &srv);
    context->PSSetShader(p.copyPs.Get(), nullptr, 0);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
}

// The full-resolution crops' centre in eye `s` (uv): the focus box's centre (its tangents in the eye: its turn against the
// eye is small), else the eye's centre.
void crop_centre(const KeptFrame::Source& s, float& cx, float& cy) {
    const WarpGeometry& g = s.geometry;
    cx = 0.5f, cy = 0.5f;
    if (s.focusMotion && s.focusTan[1] > s.focusTan[0] && g.outTan[1] > g.outTan[0] && g.outTan[2] > g.outTan[3]) {
        cx = (0.5f * (s.focusTan[0] + s.focusTan[1]) - g.outTan[0]) / (g.outTan[1] - g.outTan[0]);
        cy = (g.outTan[2] - 0.5f * (s.focusTan[2] + s.focusTan[3])) / (g.outTan[2] - g.outTan[3]);
    }
}

// The crops' diagnostic images (kWarpDiagImages per crop slot, RGBA8, half the crop each way): made once.
bool diag_ready(ID3D11Device* device) {
    WarpPass& w = fg.warp;
    if (w.diags)
        return true;
    if (w.diagFailed)
        return false;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kWarpCropW, d.Height = kWarpCropH / 2, d.MipLevels = 1, d.ArraySize = kWarpCropSlots * kWarpDiagImages;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &w.diags))) {
        w.diagFailed = true;
        logf("framegen: the glitch capture's diagnostic images (%ux%u x %u) couldn't be made: the crops without them",
             d.Width, d.Height, d.ArraySize);
        return false;
    }
    w.diagRtvs.resize(d.ArraySize);
    for (uint64_t& q : w.diagSeq)
        q = UINT64_MAX;
    logf("framegen: the glitch capture's diagnostic images: per crop the game's vectors, head_vector, the push and the path "
         "map, %ux%u per eye (half the crop each way, the same part of the eye), both eyes side by side, %.0f MB",
         kWarpCropW / 2, kWarpCropH / 2, static_cast<double>(d.Width) * d.Height * d.ArraySize * 4 / (1024.0 * 1024.0));
    return true;
}

// The crops' diagnostic images for eye `s` of this slot, over the same part of the eye as its frame N crop: `c` the
// warp's constants (the outer view's head), `focusC` the focus view's (null: no focus view), `in` the warp's inputs.
void diag_slot(ID3D11Device* device, ID3D11DeviceContext* context, const KeptFrame::Source& s, const WarpConstants& c,
               const WarpConstants* focusC, ID3D11ShaderResourceView* const (&in)[13]) {
    WarpPass& w = fg.warp;
    if (!diag_ready(device))
        return;
    const WarpGeometry& g = s.geometry;
    float cx, cy, part[4];
    crop_centre(s, cx, cy);
    warp_crop_part(cx, cy, g.outW, g.outH, part);
    const unsigned cs = static_cast<unsigned>(fg.ringCount % kWarpCropSlots);
    const int e = static_cast<int>(s.view & 1);
    const float vx = static_cast<float>(e * static_cast<int>(kWarpCropW / 2));
    const float vw = std::min(static_cast<float>(kWarpCropW), part[2] * g.outW) / 2;
    const float vh = std::min(static_cast<float>(kWarpCropH), part[3] * g.outH) / 2;
    ID3D11ShaderResourceView* srvs[15] = {};
    for (int i = 0; i < 13; ++i)
        srvs[i] = in[i];
    srvs[13] = s.motion.Get();
    srvs[14] = focusC ? s.focusMotion.Get() : nullptr;
    context->PSSetShaderResources(0, 15, srvs);
    const D3D11_VIEWPORT vp{vx, 0, vw, vh, 0, 1};
    context->RSSetViewports(1, &vp);
    const auto pass = [&](WarpConstants k, unsigned image, float view) {
        // the viewport's pixels onto the crop's output pixels, two each way: q = (pos - dst) * size / dsz
        k.dst[0] = vx - part[0] * g.outW / 2;
        k.dst[1] = -part[1] * g.outH / 2;
        k.dsz[0] = g.outW / 2, k.dsz[1] = g.outH / 2;
        k.react2[0] = 0;  // no tint
        k.misc[2] = image == 3 ? 3.0f : 0.0f;  // the path map: warp_ps's debug 3
        k.diag[0] = static_cast<float>(image), k.diag[1] = view;
        if (k.hmVar[2] <= 0)  // framegen_head_removal 0: head_vector shown as made (nothing subtracted)
            k.hmVar[0] = k.hmVar[1] = 1;
        context->UpdateSubresource(w.constants.Get(), 0, nullptr, &k, 0, 0);
        context->PSSetShader(image == 3 ? w.ps.Get() : w.diagPs.Get(), nullptr, 0);
        context->Draw(3, 0);
    };
    for (unsigned image = 0; image < kWarpDiagImages; ++image) {
        const unsigned slice = cs * kWarpDiagImages + image;
        if (!w.diagRtvs[slice]) {
            D3D11_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            rv.Texture2DArray.FirstArraySlice = slice;
            rv.Texture2DArray.ArraySize = 1;
            if (FAILED(device->CreateRenderTargetView(w.diags.Get(), &rv, &w.diagRtvs[slice])))
                continue;
        }
        context->OMSetRenderTargets(1, w.diagRtvs[slice].GetAddressOf(), nullptr);  // (no UAV: the path map counts nothing)
        pass(c, image, 0);
        if (focusC && image < 2)  // the focus view's own vectors and head_vector over its box
            pass(*focusC, image, 1);
    }
    ID3D11ShaderResourceView* none[15] = {};
    context->PSSetShaderResources(0, 15, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    w.diagSeq[cs] = fg.ringCount;
}

// A diagnostic image slice as a PNG in the logs folder's captures.
bool diag_write(ID3D11Device* device, ID3D11DeviceContext* context, unsigned slice, const std::wstring& name) {
    WarpPass& w = fg.warp;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kWarpCropW, d.Height = kWarpCropH / 2, d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> one;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &one)))
        return false;
    context->CopySubresourceRegion(one.Get(), 0, 0, 0, 0, w.diags.Get(), slice, nullptr);
    std::vector<uint8_t> bgra;
    unsigned width = 0, height = 0;
    if (!simqvfr::d3d11_read_bgra8(one.Get(), bgra, width, height))
        return false;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return simqvfr::write_png_bgra((dir / name).wstring(), bgra, width, height);
}

// The glitch capture for eye `s` of this slot: its generated eye (in `target` at (x, y)) and frame N's, into this slot's
// two slices.
void snap_slot(ID3D11Device* device, ID3D11DeviceContext* context, const KeptFrame::Source& s, const WarpConstants& c,
               ID3D11ShaderResourceView* frameN, ID3D11Texture2D* target, int64_t format, int32_t x, int32_t y) {
    const WarpGeometry& g = s.geometry;
    if (!snap_ready(device, static_cast<unsigned>(g.outW), static_cast<unsigned>(g.outH), static_cast<DXGI_FORMAT>(format)))
        return;
    const Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> generated = cached_srv(device, target, format);
    if (!generated)
        return;
    D3D11_TEXTURE2D_DESC td, nd;
    target->GetDesc(&td);
    s.image->GetDesc(&nd);
    const float whole[4] = {0, 0, 1, 1};
    const unsigned base = static_cast<unsigned>(fg.ringCount % fg.warp.snapSlots) * 2;
    const int e = static_cast<int>(s.view & 1);
    snap_draw(device, context, c, generated.Get(), td.Width, td.Height, static_cast<float>(x), static_cast<float>(y),
              static_cast<float>(s.dstW), static_cast<float>(s.dstH), whole, base + 0, e);
    snap_draw(device, context, c, frameN, nd.Width, nd.Height, static_cast<float>(s.original.imageRect.offset.x),
              static_cast<float>(s.original.imageRect.offset.y), g.outW, g.outH, whole, base + 1, e);
    fg.warp.snapSeq[base / 2] = fg.ringCount;
    if (!crop_ready(device, static_cast<DXGI_FORMAT>(format)))
        return;
    float cx, cy;
    crop_centre(s, cx, cy);
    const unsigned cs = static_cast<unsigned>(fg.ringCount % kWarpCropSlots);
    float part[4];
    warp_crop_part(cx, cy, static_cast<float>(s.dstW), static_cast<float>(s.dstH), part);
    crop_draw(device, context, c, generated.Get(), td.Width, td.Height, static_cast<float>(x), static_cast<float>(y),
              static_cast<float>(s.dstW), static_cast<float>(s.dstH), part, cs * 2 + 0, e);
    warp_crop_part(cx, cy, g.outW, g.outH, part);
    crop_draw(device, context, c, frameN, nd.Width, nd.Height, static_cast<float>(s.original.imageRect.offset.x),
              static_cast<float>(s.original.imageRect.offset.y), g.outW, g.outH, part, cs * 2 + 1, e);
    fg.warp.cropSeq[cs] = fg.ringCount;
    std::memcpy(fg.warp.cropPart[cs][e], part, sizeof(part));
}

// The glitch capture's slice as a PNG in the logs folder's captures.
bool snap_write(ID3D11Device* device, ID3D11DeviceContext* context, unsigned slice, const std::wstring& name) {
    WarpPass& w = fg.warp;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 2 * w.snapW, d.Height = w.snapH, d.MipLevels = d.ArraySize = 1;
    d.Format = w.snapFormat;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> one;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &one)))
        return false;
    context->CopySubresourceRegion(one.Get(), 0, 0, 0, 0, w.snaps.Get(), slice, nullptr);
    std::vector<uint8_t> bgra;
    unsigned width = 0, height = 0;
    if (!simqvfr::d3d11_read_bgra8(one.Get(), bgra, width, height))
        return false;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return simqvfr::write_png_bgra((dir / name).wstring(), bgra, width, height);
}

// A full-resolution crop slice as a PNG in the logs folder's captures.
bool crop_write(ID3D11Device* device, ID3D11DeviceContext* context, unsigned slice, const std::wstring& name) {
    WarpPass& w = fg.warp;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 2 * kWarpCropW, d.Height = kWarpCropH, d.MipLevels = d.ArraySize = 1;
    d.Format = w.cropFormat;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> one;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &one)))
        return false;
    context->CopySubresourceRegion(one.Get(), 0, 0, 0, 0, w.crops.Get(), slice, nullptr);
    std::vector<uint8_t> bgra;
    unsigned width = 0, height = 0;
    if (!simqvfr::d3d11_read_bgra8(one.Get(), bgra, width, height))
        return false;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return simqvfr::write_png_bgra((dir / name).wstring(), bgra, width, height);
}

// The colour check's luma texture `l` at w x h: made or made again for a new size (its frame forgotten).
bool luma_texture(ID3D11Device* device, WarpPass::Luma& l, unsigned w, unsigned h) {
    if (l.texture && l.w == w && l.h == h)
        return true;
    l = WarpPass::Luma{};
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w, d.Height = h, d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R16_FLOAT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &l.texture)) ||
        FAILED(device->CreateRenderTargetView(l.texture.Get(), nullptr, &l.rtv)) ||
        FAILED(device->CreateShaderResourceView(l.texture.Get(), nullptr, &l.srv))) {
        l = WarpPass::Luma{};
        return false;
    }
    l.w = w, l.h = h;
    return true;
}

// The reactive mask's breadcrumb: eye `e`'s first mask copied whole into a staging texture in this slot (its texture
// acquired for the slot), read back a few slots on without waiting (reactive_probe_read); once per eye a session.
void reactive_probe(ID3D11Device* device, ID3D11DeviceContext* context, int e, ID3D11ShaderResourceView* srv) {
    WarpPass::ReactiveProbe& p = fg.warp.reactiveProbe[e];
    if (!warpSettings.diag || p.done || p.pending)  // framegen_diag
        return;
    p.done = true;  // (made again only by a new session)
    Microsoft::WRL::ComPtr<ID3D11Resource> r;
    srv->GetResource(&r);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> t;
    D3D11_TEXTURE2D_DESC d{};
    if (r && SUCCEEDED(r.As(&t)))
        t->GetDesc(&d);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    srv->GetDesc(&sv);
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = d.Width, sd.Height = d.Height, sd.MipLevels = sd.ArraySize = 1;
    sd.Format = d.Format;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!t || d.SampleDesc.Count != 1 || FAILED(device->CreateTexture2D(&sd, nullptr, &p.staging))) {
        logf("framegen: reactive mask, eye %d: not read back (%s): its nonzero share unknown", e,
             !t ? "not a 2D texture" : d.SampleDesc.Count != 1 ? "multisampled" : "no staging texture");
        return;
    }
    context->CopySubresourceRegion(p.staging.Get(), 0, 0, 0, 0, t.Get(), 0, nullptr);
    p.format = sv.Format;
    p.w = d.Width, p.h = d.Height;
    p.pending = true;
}

// The probes' read-backs (DO_NOT_WAIT: tried each slot, given up after 300): the mask's share of nonzero texels, over
// the threshold, its largest value and mean, logged once per eye.
void reactive_probe_read(ID3D11DeviceContext* context) {
    for (int e = 0; e < 2; ++e) {
        WarpPass::ReactiveProbe& p = fg.warp.reactiveProbe[e];
        if (!p.pending)
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (context->Map(p.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) {
            if (++p.tries > 300) {
                p.pending = false;
                p.staging.Reset();
                logf("framegen: reactive mask, eye %d: its read-back never came (300 slots): its nonzero share unknown", e);
            }
            continue;
        }
        uint64_t nonzero = 0, over = 0, decoded = 0;
        uint64_t byteCount[256] = {};  // its texels' bytes (an 8-bit unorm mask's value x 255: its flags)
        double sum = 0;
        float largest = 0;
        unsigned bytes = 0;
        float v = 0;
        bool known = true;
        const int bits = reactive_bits();
        for (unsigned y = 0; y < p.h && known; ++y) {
            const auto* row = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
            for (unsigned x = 0; x < p.w; ++x) {
                if (!warp_mask_texel(p.format, row + static_cast<size_t>(x) * (bytes ? bytes : 1), v, bytes)) {
                    known = false;
                    break;
                }
                ++decoded;
                nonzero += v != 0 ? 1 : 0;
                const unsigned b = static_cast<unsigned>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
                ++byteCount[b];
                over += bits == kWarpReactiveThresholdMode ? (warp_reactive_weight(v, warpSettings.reactiveThreshold) > 0 ? 1 : 0)
                                                           : static_cast<uint64_t>(warp_reactive_bit_hold(b, bits));
                sum += v;
                largest = std::max(largest, v);
            }
        }
        context->Unmap(p.staging.Get(), 0);
        p.pending = false;
        p.staging.Reset();
        const double n = decoded ? static_cast<double>(decoded) : 1.0;
        const char* which = p.reads++ ? "read back" : "first read back";
        if (!known) {
            logf("framegen: reactive mask, eye %d, %s: %ux%u, format %d not decoded here: its share unknown", e, which, p.w,
                 p.h, static_cast<int>(p.format));
            continue;
        }
        char held[96];
        if (bits == kWarpReactiveThresholdMode)
            std::snprintf(held, sizeof(held), "over the threshold %.2f", warpSettings.reactiveThreshold);
        else if (bits == 0)
            std::snprintf(held, sizeof(held), "held (framegen_reactive_bits 0: nothing held)");
        else
            std::snprintf(held, sizeof(held), "with one of the bits 0x%02x (held)", bits);
        logf("framegen: reactive mask, eye %d, %s (%d slots on): %ux%u format %d: %.2f%% of its texels nonzero, %.2f%% %s; "
             "its largest %.3f, mean %.4f; its bytes: %s%s",
             e, which, p.tries, p.w, p.h, static_cast<int>(p.format), 100.0 * static_cast<double>(nonzero) / n,
             100.0 * static_cast<double>(over) / n, held, largest, sum / n,
             warp_mask_top_bytes(byteCount, decoded, 8).c_str(),
             nonzero ? "" : " (all zero in this frame: nothing held until the game marks particles)");
        p.tries = 0;
    }
}

// The head's turn (deg) and move (mm) between the two real frames of a WarpHead.
void head_amount(const WarpHead& h, float& turnDeg, float& moveMm) {
    const float trace = h.turn[0] + h.turn[4] + h.turn[8];
    turnDeg = static_cast<float>(std::acos(std::clamp((trace - 1.0) / 2.0, -1.0, 1.0)) * 57.29577951308232);
    moveMm = 1000.0f * std::sqrt(h.move[0] * h.move[0] + h.move[1] * h.move[1] + h.move[2] * h.move[2]);
}

// The head removal check's frame for view `view` (0-1 an eye's outer view, 2-3 its focus view): when due (once a stats
// window, a frame whose head moved over 0.2 deg or 2 mm between its two real frames, so head_vector has something to
// show), its vectors and depth copied whole into staging textures (acquired for the slot), with what head_vector is made
// from; read back a few slots on (head_probe_read).
void head_probe(ID3D11Device* device, ID3D11DeviceContext* context, int view, ID3D11ShaderResourceView* vectors,
                ID3D11ShaderResourceView* depth, const WarpHead& head, const WarpHead& swapped, const float (&tan)[4],
                float vecW, float vecH, float jx, float jy, const KeptFrame::Source& s) {
    WarpPass::HeadProbe& p = fg.warp.headProbe[view];
    if (!warpSettings.diag || p.done || p.pending || !head.on || !vectors || !depth)  // framegen_diag
        return;
    float turn, move;
    head_amount(head, turn, move);
    if (turn < 0.2f && move < 2.0f) {
        ++p.still;
        return;
    }
    p.done = true;  // (again next window)
    const auto texture = [](ID3D11ShaderResourceView* v, D3D11_TEXTURE2D_DESC& d, DXGI_FORMAT& viewFormat) {
        Microsoft::WRL::ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)))
            t->GetDesc(&d);
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        v->GetDesc(&sv);
        viewFormat = sv.Format;
        return t;
    };
    D3D11_TEXTURE2D_DESC vd{}, dd{};
    DXGI_FORMAT vf = DXGI_FORMAT_UNKNOWN, df = DXGI_FORMAT_UNKNOWN;
    const Microsoft::WRL::ComPtr<ID3D11Texture2D> vt = texture(vectors, vd, vf), dt = texture(depth, dd, df);
    const auto staging = [&](Microsoft::WRL::ComPtr<ID3D11Texture2D>& out, const D3D11_TEXTURE2D_DESC& d) {
        if (out) {
            D3D11_TEXTURE2D_DESC have{};
            out->GetDesc(&have);
            if (have.Width == d.Width && have.Height == d.Height && have.Format == d.Format)
                return true;
            out.Reset();
        }
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = d.Width, sd.Height = d.Height, sd.MipLevels = sd.ArraySize = 1;
        sd.Format = d.Format;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &out));
    };
    if (!vt || !dt || vd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1 || vd.Width != dd.Width ||
        vd.Height != dd.Height || !staging(p.vec, vd) || !staging(p.depth, dd)) {
        logf("framegen: head removal check: view %d not read back (%s)", view,
             !vt || !dt                                                   ? "not 2D textures"
             : vd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1       ? "multisampled"
             : vd.Width != dd.Width || vd.Height != dd.Height             ? "the vectors and depth of different sizes"
                                                                          : "no staging textures");
        return;
    }
    context->CopySubresourceRegion(p.vec.Get(), 0, 0, 0, 0, vt.Get(), 0, nullptr);
    context->CopySubresourceRegion(p.depth.Get(), 0, 0, 0, 0, dt.Get(), 0, nullptr);
    p.vecFormat = vf != DXGI_FORMAT_UNKNOWN ? vf : vd.Format;
    p.depthFormat = df != DXGI_FORMAT_UNKNOWN ? df : dd.Format;
    p.w = vd.Width, p.h = vd.Height;
    p.head = head, p.swapped = swapped;
    std::memcpy(p.tan, tan, sizeof(p.tan));
    p.vecW = vecW, p.vecH = vecH, p.jx = jx, p.jy = jy;
    p.t0 = s.depthTerms[0], p.t1 = s.depthTerms[1], p.reversed = s.depthReversed;
    p.turnDeg = turn, p.moveMm = move;
    p.mode = warpSettings.headRemoval;
    p.pending = true;
    p.tries = 0;
}

// The head removal check's read-backs (DO_NOT_WAIT, tried each slot, given up after 300): per view, over a grid of its
// texels, car-attached (nearer than 1.5 m) and the world (past 20 m): the game's vector, head_vector, and the residual
// under each convention (kWarpHeadRemovalNames), medians and 90th percentiles; three lines per view.
void head_probe_read(ID3D11DeviceContext* context) {
    static const char* const shortName[kWarpHeadRemovalModes] = {"off", "as made", "y flipped", "x flipped",
                                                                 "halved", "doubled", "poses swapped"};
    for (int view = 0; view < 4; ++view) {
        WarpPass::HeadProbe& p = fg.warp.headProbe[view];
        if (!p.pending)
            continue;
        D3D11_MAPPED_SUBRESOURCE mv{}, md{};
        if (context->Map(p.vec.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mv) != S_OK) {
            if (++p.tries > 300) {
                p.pending = false;
                logf("framegen: head removal check: view %d's read-back never came (300 slots)", view);
            }
            continue;
        }
        if (context->Map(p.depth.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &md) != S_OK) {
            context->Unmap(p.vec.Get(), 0);
            if (++p.tries > 300) {
                p.pending = false;
                logf("framegen: head removal check: view %d's depth read-back never came (300 slots)", view);
            }
            continue;
        }
        p.pending = false;
        const unsigned vb = warp_vector_texel_bytes(p.vecFormat);
        float probe = 0;
        unsigned db = 0;
        const bool depthKnown =
            p.w && p.h && warp_depth_texel(p.depthFormat, static_cast<const uint8_t*>(md.pData), probe, db);
        if (!vb || !depthKnown) {
            context->Unmap(p.vec.Get(), 0);
            context->Unmap(p.depth.Get(), 0);
            logf("framegen: head removal check: view %d: vectors format %d or depth format %d not read here", view,
                 static_cast<int>(p.vecFormat), static_cast<int>(p.depthFormat));
            continue;
        }
        // about 40000 texels of the view, evenly
        const unsigned step =
            std::max(1u, static_cast<unsigned>(std::sqrt(static_cast<double>(p.w) * p.h / 40000.0)));
        std::vector<WarpHeadSample> nearS, farS;
        size_t sampled = 0;
        const float sx = p.vecW / static_cast<float>(p.w), sy = p.vecH / static_cast<float>(p.h);
        for (unsigned ty = step / 2; ty < p.h; ty += step) {
            const auto* vrow = static_cast<const uint8_t*>(mv.pData) + static_cast<size_t>(ty) * mv.RowPitch;
            const auto* drow = static_cast<const uint8_t*>(md.pData) + static_cast<size_t>(ty) * md.RowPitch;
            for (unsigned tx = step / 2; tx < p.w; tx += step) {
                float d = 0, gx = 0, gy = 0;
                unsigned bytes = 0;
                warp_depth_texel(p.depthFormat, drow + static_cast<size_t>(tx) * db, d, bytes);
                warp_vector_texel(p.vecFormat, vrow + static_cast<size_t>(tx) * vb, gx, gy);
                if (!std::isfinite(gx) || !std::isfinite(gy) || !std::isfinite(d))
                    continue;
                ++sampled;
                const float z = warp_distance_of(d, p.t0, p.t1, p.reversed);
                const bool isNear = z < kWarpHeadCheckNearM, isFar = z > kWarpHeadCheckFarM;
                if (!isNear && !isFar)
                    continue;
                // the shader's head_vector at this texel's centre (push_ps: pos.xy), the jitter taken off
                const float x = (static_cast<float>(tx) + 0.5f - p.jx) * sx;
                const float y = (static_cast<float>(ty) + 0.5f - p.jy) * sy;
                const Vec2 h = warp_head_vector(p.head, p.tan, p.vecW, p.vecH, x, y, z);
                const Vec2 hs = warp_head_vector(p.swapped, p.tan, p.vecW, p.vecH, x, y, z);
                (isNear ? nearS : farS).push_back({gx, gy, h.x, h.y, hs.x, hs.y});
            }
        }
        context->Unmap(p.vec.Get(), 0);
        context->Unmap(p.depth.Get(), 0);
        static const char* const viewName[4] = {"eye 0, outer", "eye 1, outer", "eye 0, focus", "eye 1, focus"};
        logf("framegen: head removal check: view %d (%s, %ux%u, render %.0fx%.0f px): the head turned %.2f deg and moved "
             "%.1f mm between real frames N-1 and N; %zu texels sampled (every %u each way), %zu car-attached (< %.1f m), "
             "%zu world (> %.0f m); framegen_head_removal %d then (%s); vectors in the view's render px, x right, y down, "
             "towards N-1 (%u frames this window passed over with the head still)",
             view, viewName[view], p.w, p.h, p.vecW, p.vecH, p.turnDeg, p.moveMm, sampled, step, nearS.size(),
             kWarpHeadCheckNearM, farS.size(), kWarpHeadCheckFarM, p.mode, kWarpHeadRemovalNames[p.mode],
             static_cast<unsigned>(p.still));
        p.still = 0;
        for (int k = 0; k < 2; ++k) {
            const WarpHeadClass c = warp_head_class(k == 0 ? nearS : farS);
            const char* what = k == 0 ? "car-attached" : "world";
            if (!c.n) {
                logf("framegen: head removal check: view %d %s: no texels", view, what);
                continue;
            }
            std::string variants;
            for (int m = 0; m < kWarpHeadRemovalModes; ++m) {
                char one[64];
                std::snprintf(one, sizeof(one), "%s%s %.2f/%.2f", m ? ", " : "", shortName[m], c.med[m], c.p90[m]);
                variants += one;
            }
            logf("framegen: head removal check: view %d %s (%zu): game x %.2f y %.2f (|g| p90 %.2f); head_vector x %.2f y "
                 "%.2f (|h| p90 %.2f); residual g - h x %.2f y %.2f; |residual| median/p90: %s; smallest: %s (%.2f px, as "
                 "made %.2f)%s",
                 view, what, c.n, c.gx, c.gy, c.gP90, c.hx, c.hy, c.hP90, c.rx, c.ry, variants.c_str(), shortName[c.best],
                 c.med[c.best], c.med[1],
                 k == 0 ? " (car-attached: the right convention leaves ~0)" : " (the world: the car's own motion remains)");
        }
    }
}

// Frame N's composed eye `s` extrapolated into `target` at (x, y). On the game's immediate context, its state
// guarded by the caller. False: not drawn (the caller copies).
bool warp_draw(ID3D11Device* device, ID3D11DeviceContext* context, const KeptFrame::Source& s, ID3D11Texture2D* target,
               int64_t format, int32_t x, int32_t y) {
    WarpPass& w = fg.warp;
    if (s.original.imageArrayIndex != 0)  // (the composed output is never an array)
        return false;
    const Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> colour = cached_srv(device, s.image.Get(), format);
    const Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv = cached_rtv(device, target, format);
    const int e = s.view & 1;
    if (!colour || !rtv || !push_map(device, e, s.texW, s.texH))
        return false;
    const bool focus = s.focusMotion && push_map(device, 2 + e, s.focusTexW, s.focusTexH);
    D3D11_TEXTURE2D_DESC desc;
    s.image->GetDesc(&desc);
    const WarpGeometry& g = s.geometry;
    const WarpThresholds t = warp_thresholds(warpSettings.suppression);
    const Vec2 scale = warp_vector_scale(g);
    WarpConstants c{};
    std::memcpy(c.outTan, g.outTan, sizeof(c.outTan));
    std::memcpy(c.outerTan, g.outerTan, sizeof(c.outerTan));
    c.size[0] = g.outW, c.size[1] = g.outH, c.size[2] = static_cast<float>(s.texW), c.size[3] = static_cast<float>(s.texH);
    c.src[0] = static_cast<float>(s.original.imageRect.offset.x);
    c.src[1] = static_cast<float>(s.original.imageRect.offset.y);
    c.src[2] = static_cast<float>(desc.Width);
    c.src[3] = static_cast<float>(desc.Height);
    c.dst[0] = static_cast<float>(x);
    c.dst[1] = static_cast<float>(y);
    c.dsz[0] = static_cast<float>(s.dstW);
    c.dsz[1] = static_cast<float>(s.dstH);
    c.dst[2] = g.outW * static_cast<float>(std::clamp(warpSettings.motionLimitPercent, 1, 50)) / 100.0f;
    c.dst[3] = fg.fraction;  // this slot's share of the vectors' span (warp_fraction)
    c.thr[0] = t.residualPx, c.thr[1] = t.motionPx, c.thr[2] = t.depthRatio;
    c.thr[3] = t.on && warpSettings.softBlend ? 1.0f : 0.0f;  // framegen_warp_soft_blend 0: no blend with frame N's pixel
    c.misc[0] = scale.x, c.misc[1] = scale.y, c.misc[2] = static_cast<float>(warpSettings.debug), c.misc[3] = s.depthTerms[0];
    c.misc2[0] = s.depthTerms[1];
    c.misc2[1] = kWarpStill;
    c.misc2[2] = s.depthReversed ? 1.0f : 0.0f;
    c.jit[0] = s.jitter[0], c.jit[1] = s.jitter[1];  // read where the jittered depth and vectors hold the point
    // The head's own motion out of the vectors (push_ps head_vector), each view with its own.
    const auto headConstants = [](WarpConstants& k, const WarpHead& h, const float (&tan)[4], float vecW, float vecH,
                                  unsigned texW, unsigned texH, float jx, float jy) {
        k.hmMisc[0] = h.on && texW && texH && vecW > 0 && vecH > 0 ? 1.0f : 0.0f;
        if (k.hmMisc[0] <= 0)
            return;
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? k.hm0 : r == 1 ? k.hm1 : k.hm2;
            row[0] = h.turn[r * 3], row[1] = h.turn[r * 3 + 1], row[2] = h.turn[r * 3 + 2], row[3] = h.move[r];
        }
        std::memcpy(k.hmTan, tan, sizeof(k.hmTan));
        std::memcpy(k.hmPrev, h.prevTan, sizeof(k.hmPrev));
        k.hmSize[0] = vecW / static_cast<float>(texW), k.hmSize[1] = vecH / static_cast<float>(texH);
        k.hmSize[2] = vecW, k.hmSize[3] = vecH;
        k.hmMisc[1] = jx, k.hmMisc[2] = jy;
    };
    // framegen_head_removal: which convention is subtracted (0 none; 6 the poses swapped: their own head_vector).
    const int headMode = warpSettings.headRemoval;
    const WarpHead& outerHead = headMode == 6 ? s.headSwapped : s.head;
    const WarpHead& focusHead = headMode == 6 ? s.focusHeadSwapped : s.focusHead;
    headConstants(c, outerHead, g.outerTan, g.vecW, g.vecH, s.texW, s.texH, s.jitter[0], s.jitter[1]);
    warp_head_removal_scale(headMode, c.hmVar[0], c.hmVar[1]);
    c.hmVar[2] = headMode != 0 ? 1.0f : 0.0f;
    if (headMode == 6)
        c.hmVar[0] = c.hmVar[1] = 1;
    context->PSSetSamplers(0, 1, w.sampler.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, w.constants.GetAddressOf());
    context->VSSetShader(w.vs.Get(), nullptr, 0);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    draw_push(context, e, c, s.motion.Get(), s.depth.Get());  // the outer view's push map, at its vectors' size
    // The head removal check (once a stats window per view, a frame with the head moving): the vectors as made.
    head_probe(device, context, e, s.motion.Get(), s.depth.Get(), s.head, s.headSwapped, g.outerTan, g.vecW, g.vecH,
               s.jitter[0], s.jitter[1], s);
    if (focus) {  // the focus view's own, at its vectors' size: its vectors scaled from its pixels to the output's
        WarpConstants fc = c;
        fc.size[2] = static_cast<float>(s.focusTexW);
        fc.size[3] = static_cast<float>(s.focusTexH);
        fc.misc[0] = s.focusScale[0];
        fc.misc[1] = s.focusScale[1];
        headConstants(fc, focusHead, s.focusTan, s.focusVecW, s.focusVecH, s.focusTexW, s.focusTexH, s.jitter[2],
                      s.jitter[3]);
        draw_push(context, 2 + e, fc, s.focusMotion.Get(), s.focusDepth.Get());
        head_probe(device, context, 2 + e, s.focusMotion.Get(), s.focusDepth.Get(), s.focusHead, s.focusHeadSwapped,
                   s.focusTan, s.focusVecW, s.focusVecH, s.jitter[2], s.jitter[3], s);
        std::memcpy(c.focusTan, s.focusTan, sizeof(c.focusTan));
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.rot0 : r == 1 ? c.rot1 : c.rot2;
            row[0] = s.focusRotation[r * 3], row[1] = s.focusRotation[r * 3 + 1], row[2] = s.focusRotation[r * 3 + 2];
        }
        c.focus[0] = 1;
        c.focus[1] = s.focusFeather;
        c.focus[2] = static_cast<float>(s.focusTexW);
        c.focus[3] = static_cast<float>(s.focusTexH);
        c.jit[2] = s.jitter[2], c.jit[3] = s.jitter[3];
        ++w.focusWarped;
    }
    cost_mark(kCostPush);
    // The warp's counted pixels (its statistics): every 16th each way with framegen_trim_counts on the D3D12 backend.
    c.cnt[0] = trim_on(warpSettings.trimCounts) ? static_cast<float>(kWarpCountMaskTrimmed) : 0.0f;
    c.cnt[1] = warpSettings.disocclusionBg ? 1.0f : 0.0f;
    w.countEvery = warp_count_every(c.cnt[0] > 0 ? kWarpCountMaskTrimmed : kWarpCountMaskDefault);
    // The colour check: the real frame before N's luma, kept at its first warp, with the head's turn since.
    const unsigned lumaW = (static_cast<unsigned>(g.outW) + 1) / 2, lumaH = (static_cast<unsigned>(g.outH) + 1) / 2;
    int before = -1;
    for (int k = 0; k < 2; ++k) {
        const WarpPass::Luma& l = w.luma[e][k];
        if (l.texture && l.w == lumaW && l.h == lumaH && fg.previousRealTime > 0 && l.time == fg.previousRealTime)
            before = k;
    }
    ID3D11ShaderResourceView* histSrv = nullptr;
    if (before >= 0) {
        const WarpPass::Luma& l = w.luma[e][before];
        float turn[9];
        warp_turn(l.orientation, s.orientation, turn);
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.hrot0 : r == 1 ? c.hrot1 : c.hrot2;
            row[0] = turn[r * 3], row[1] = turn[r * 3 + 1], row[2] = turn[r * 3 + 2];
        }
        c.hist[0] = 1;
        c.hist[1] = static_cast<float>(lumaW);
        c.hist[2] = static_cast<float>(lumaH);
        c.hist[3] = kWarpColourMismatch;
        histSrv = l.srv.Get();
        ++w.checked;
    }
    // The head's motion to the slot (its predicted pose): drawn here, the slot's pose submitted (end_generated).
    if (warpSettings.head && fg.slotPoseValid && e < 2) {
        const XrPosef& p = fg.slotPose[e];
        const float slotQ[4] = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
        float rel[9];
        warp_turn(s.orientation, slotQ, rel);  // the slot's eye frame -> frame N's
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.hrel0 : r == 1 ? c.hrel1 : c.hrel2;
            row[0] = rel[r * 3], row[1] = rel[r * 3 + 1], row[2] = rel[r * 3 + 2];
        }
        float n[9];
        warp_quat_matrix(s.orientation, n);
        const float d[3] = {p.position.x - s.position[0], p.position.y - s.position[1], p.position.z - s.position[2]};
        for (int r = 0; r < 3; ++r)  // frame N's eye frame: its matrix's transpose
            c.head[r] = n[0 * 3 + r] * d[0] + n[1 * 3 + r] * d[1] + n[2 * 3 + r] * d[2];
        c.head[3] = 1;
        const float trace = rel[0] + rel[4] + rel[8];
        const double turnDeg = std::acos(std::clamp((trace - 1.0) / 2.0, -1.0, 1.0)) * 57.29577951308232;
        fg.current.turnDeg = std::max(fg.current.turnDeg, static_cast<float>(turnDeg));
        fg.current.moveMm = std::max(fg.current.moveMm, static_cast<float>(1000.0 * std::sqrt(
                                                            static_cast<double>(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]))));
        fg.headTurnSum += turnDeg;
        fg.headTurnMax = std::max(fg.headTurnMax, turnDeg);
        fg.headMoveSum += 1000.0 * std::sqrt(static_cast<double>(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
        ++fg.headSlots;
    }
    // The game's UI: its mask's pixels kept from the real frame.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> uiSrv;
    if (s.uiMask)
        uiSrv = cached_srv(device, s.uiMask.Get(), DXGI_FORMAT_R8_UNORM);
    if (uiSrv) {
        c.ui[0] = 1;
        std::memcpy(c.uiOuter, s.uiOuter, sizeof(c.uiOuter));
        std::memcpy(c.uiFocus, s.uiFocus, sizeof(c.uiFocus));
        ++w.uiMasked;
    }
    c.ui[1] = fg.cover ? 1.0f : 0.0f;
    // The reactive mask (particles kept where frame N drew them): the outer view's, and the focus view's in its box.
    const bool focusReactive = focus && s.focusReactive;
    if (s.reactive || focusReactive) {
        c.react[0] = s.reactive ? 1.0f : 0.0f;
        c.react[1] = focusReactive ? 1.0f : 0.0f;
        c.react[2] = warpSettings.reactiveThreshold;
        c.react[3] = static_cast<float>(reactive_bits());  // -1 the threshold, 0 off, 1-255 its flags (ini, mod, core)
        c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
        ++w.reactiveEyes;
        w.focusReactiveEyes += focusReactive ? 1 : 0;
        if (s.reactive)
            reactive_probe(device, context, e, s.reactive.Get());
    }
    // The glass mask (the scene before and after its translucent layers): the outer view's, and the focus view's in its box.
    const bool outerGlass = s.glassOpaque && s.glassComposed, focusGlass = focus && s.focusGlassOpaque && s.focusGlassComposed;
    if (outerGlass || focusGlass) {
        c.glass[0] = outerGlass ? 1.0f : 0.0f;
        c.glass[1] = focusGlass ? 1.0f : 0.0f;
        c.glass[2] = warpSettings.glassThreshold;
        c.glass[3] = static_cast<float>(warp_glass_mode_run(warpSettings.glassMode));
        c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
        ++w.glassEyes;
        w.focusGlassEyes += focusGlass ? 1 : 0;
    }
    context->UpdateSubresource(w.constants.Get(), 0, nullptr, &c, 0, 0);
    const D3D11_VIEWPORT vp{static_cast<float>(x), static_cast<float>(y), static_cast<float>(s.dstW),
                            static_cast<float>(s.dstH), 0, 1};
    context->RSSetViewports(1, &vp);
    ID3D11UnorderedAccessView* uavs[1] = {w.countsUav.Get()};
    context->OMSetRenderTargetsAndUnorderedAccessViews(1, rtv.GetAddressOf(), nullptr, 1, 1, uavs, nullptr);
    ID3D11ShaderResourceView* in[13] = {colour.Get(), w.pushSrv[e].Get(), s.depth.Get(),
                                        focus ? w.pushSrv[2 + e].Get() : nullptr, focus ? s.focusDepth.Get() : nullptr,
                                        histSrv, uiSrv.Get(), s.reactive.Get(), focusReactive ? s.focusReactive.Get() : nullptr,
                                        outerGlass ? s.glassOpaque.Get() : nullptr, outerGlass ? s.glassComposed.Get() : nullptr,
                                        focusGlass ? s.focusGlassOpaque.Get() : nullptr,
                                        focusGlass ? s.focusGlassComposed.Get() : nullptr};
    context->PSSetShaderResources(0, 13, in);
    context->PSSetShader(w.ps.Get(), nullptr, 0);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none[13] = {};
    context->PSSetShaderResources(0, 13, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    cost_mark(kCostWarp);
    // The glitch capture's diagnostic images over its crop (the game's vectors, head_vector, the push, the path map):
    // the focus view's pass with its own head and scale (the warp's constants with the focus view's head_vector terms).
    if (warpSettings.capture) {
        WarpConstants dc = c;
        if (focus) {
            headConstants(dc, focusHead, s.focusTan, s.focusVecW, s.focusVecH, s.focusTexW, s.focusTexH, s.jitter[2],
                          s.jitter[3]);
            dc.misc[0] = s.focusScale[0];
            dc.misc[1] = s.focusScale[1];
        }
        diag_slot(device, context, s, c, focus ? &dc : nullptr, in);
        cost_mark(kCostCapture);
    }
    ++w.warped;
    const_cast<KeptFrame::Source&>(s).headed = c.head[3] > 0;
    ++fg.current.eyes;
    fg.current.genIndex = std::max(v4d3d11_out_index(target), framegen_d3d12_out_index(target));
    fg.current.frameIndex = std::max(v4d3d11_out_index(s.image.Get()), framegen_d3d12_out_index(s.image.Get()));
    fg.current.focusOwn += focus ? 1 : 0;
    fg.current.uiMask += uiSrv ? 1 : 0;
    fg.current.reactive += c.react[0] > 0 || c.react[1] > 0 || c.glass[0] > 0 || c.glass[1] > 0 ? 1 : 0;
    fg.current.colourCheck += histSrv ? 1 : 0;
    fg.current.headed += c.head[3] > 0 ? 1 : 0;
    // Frame N's luma kept for the next real frame's check, once (its first warp), in the slot the check didn't read.
    bool kept = false;
    for (const WarpPass::Luma& l : w.luma[e])
        kept = kept || (l.texture && l.time == fg.realTime && l.w == lumaW && l.h == lumaH);
    if (!kept && fg.realTime > 0) {
        WarpPass::Luma& l = w.luma[e][before == 0 ? 1 : 0];
        if (luma_texture(device, l, lumaW, lumaH)) {
            const D3D11_VIEWPORT lv{0, 0, static_cast<float>(lumaW), static_cast<float>(lumaH), 0, 1};
            context->RSSetViewports(1, &lv);
            context->OMSetRenderTargets(1, l.rtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* lin[1] = {colour.Get()};
            context->PSSetShaderResources(0, 1, lin);
            context->PSSetShader(w.lumaPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* lnone[1] = {};
            context->PSSetShaderResources(0, 1, lnone);
            context->OMSetRenderTargets(0, nullptr, nullptr);
            l.time = fg.realTime;
            std::memcpy(l.orientation, s.orientation, sizeof(l.orientation));
        }
        cost_mark(kCostLuma);
    }
    if (warpSettings.capture) {
        snap_slot(device, context, s, c, colour.Get(), target, format, x, y);
        cost_mark(kCostCapture);
    }
    return true;
}

// Builds NativeD3D12WarpEye descriptors for either extrapolation (copy_kept_native_d3d12) or bidirectional
// interpolation (framegen_keep).
bool build_native_d3d12_eyes(KeptFrame& k, XrTime thisRealTime, XrTime prevRealTime, float fraction, bool forInterp,
                             std::vector<KeptFrame::Source*>& inPlace, XrSwapchain& outChain,
                             std::vector<NativeD3D12WarpEye>& eyes) {
    inPlace.clear();
    eyes.clear();
    outChain = XR_NULL_HANDLE;
    if (k.sources.empty())
        return false;
    for (KeptFrame::Source& s : k.sources)
        if (s.warp && s.image12 && s.motion12 && s.original.imageArrayIndex == 0)
            inPlace.push_back(&s);
    if (inPlace.empty()) {
        if (!forInterp) {
            for (const KeptFrame::Source& s : k.sources)
                framegen_d3d12_skipped(s.warp ? "no native D3D12 image or motion resource"
                                              : "no vectors of its frame (none from the game's mod, or not fresh)");
        }
        return false;
    }
    if (inPlace.size() > 2) {
        if (!forInterp)
            framegen_d3d12_skipped("more than two eyes in a native D3D12 slot", inPlace.size());
        return false;
    }
    outChain = inPlace[0]->original.swapchain;
    for (const KeptFrame::Source* s : inPlace)
        if (s->original.swapchain != outChain) {
            if (!forInterp)
                framegen_d3d12_skipped("the eyes in more than one chain", inPlace.size());
            return false;
        }
    const auto headConstants = [](WarpConstants& c, const WarpHead& h, const float (&tan)[4], float vecW, float vecH,
                                  unsigned texW, unsigned texH, float jx, float jy) {
        c.hmMisc[0] = h.on && texW && texH && vecW > 0 && vecH > 0 ? 1.0f : 0.0f;
        if (c.hmMisc[0] <= 0)
            return;
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.hm0 : r == 1 ? c.hm1 : c.hm2;
            row[0] = h.turn[r * 3], row[1] = h.turn[r * 3 + 1], row[2] = h.turn[r * 3 + 2], row[3] = h.move[r];
        }
        std::memcpy(c.hmTan, tan, sizeof(c.hmTan));
        std::memcpy(c.hmPrev, h.prevTan, sizeof(c.hmPrev));
        c.hmSize[0] = vecW / static_cast<float>(texW), c.hmSize[1] = vecH / static_cast<float>(texH);
        c.hmSize[2] = vecW, c.hmSize[3] = vecH;
        c.hmMisc[1] = jx, c.hmMisc[2] = jy;
    };
    WarpPass& w = fg.warp;
    const WarpThresholds thr = warp_thresholds(warpSettings.suppression);
    const int headMode = warpSettings.headRemoval;
    eyes.reserve(inPlace.size());
    for (KeptFrame::Source* sp : inPlace) {
        KeptFrame::Source& s = *sp;
        const D3D12_RESOURCE_DESC desc = s.image12->GetDesc();
        const WarpGeometry& g = s.geometry;
        const Vec2 scale = warp_vector_scale(g);
        const int e = static_cast<int>(s.view & 1);
        const XrRect2Di& r = s.original.imageRect;

        NativeD3D12WarpEye ne{};
        ne.eye = e;
        ne.frameN = s.image12.Get();
        ne.format = s.format;
        ne.dstX = r.offset.x, ne.dstY = r.offset.y, ne.dstW = s.dstW, ne.dstH = s.dstH;
        ne.srcX = r.offset.x, ne.srcY = r.offset.y, ne.srcW = r.extent.width, ne.srcH = r.extent.height;
        ne.motion = s.motion12.Get();
        ne.depth = s.depth12.Get();
        ne.motionState = s.motionState;
        ne.depthState = s.depthState;
        ne.texW = s.texW, ne.texH = s.texH;
        ne.focus = s.focusMotion12 != nullptr && s.focusTexW && s.focusTexH;
        ne.focusMotion = s.focusMotion12.Get();
        ne.focusDepth = s.focusDepth12.Get();
        ne.focusMotionState = s.focusMotionState;
        ne.focusDepthState = s.focusDepthState;
        ne.focusTexW = s.focusTexW, ne.focusTexH = s.focusTexH;
        ne.reactive = s.reactive12.Get();
        ne.focusReactive = ne.focus ? s.focusReactive12.Get() : nullptr;
        ne.reactiveState = s.reactiveState;
        ne.focusReactiveState = s.focusReactiveState;
        ne.glassOpaque = s.glassOpaque12.Get();
        ne.glassComposed = s.glassComposed12.Get();
        ne.focusGlassOpaque = ne.focus ? s.focusGlassOpaque12.Get() : nullptr;
        ne.focusGlassComposed = ne.focus ? s.focusGlassComposed12.Get() : nullptr;
        ne.glassState = s.glassState;
        ne.focusGlassState = s.focusGlassState;
        ne.realTime = thisRealTime;
        ne.previousRealTime = prevRealTime;
        std::memcpy(ne.orientation, s.orientation, sizeof(ne.orientation));
        ne.lumaW = (static_cast<unsigned>(g.outW) + 1) / 2;
        ne.lumaH = (static_cast<unsigned>(g.outH) + 1) / 2;

        WarpConstants c{};
        std::memcpy(c.outTan, g.outTan, sizeof(c.outTan));
        std::memcpy(c.outerTan, g.outerTan, sizeof(c.outerTan));
        c.size[0] = g.outW, c.size[1] = g.outH, c.size[2] = static_cast<float>(s.texW), c.size[3] = static_cast<float>(s.texH);
        c.src[0] = static_cast<float>(r.offset.x), c.src[1] = static_cast<float>(r.offset.y);
        c.src[2] = static_cast<float>(desc.Width), c.src[3] = static_cast<float>(desc.Height);
        c.dst[0] = static_cast<float>(r.offset.x), c.dst[1] = static_cast<float>(r.offset.y);
        c.dsz[0] = static_cast<float>(s.dstW), c.dsz[1] = static_cast<float>(s.dstH);
        c.dst[2] = g.outW * static_cast<float>(std::clamp(warpSettings.motionLimitPercent, 1, 50)) / 100.0f;
        c.dst[3] = fraction;
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio;
        c.thr[3] = thr.on && warpSettings.softBlend ? 1.0f : 0.0f;
        c.misc[0] = scale.x, c.misc[1] = scale.y, c.misc[2] = static_cast<float>(warpSettings.debug), c.misc[3] = s.depthTerms[0];
        c.misc2[0] = s.depthTerms[1], c.misc2[1] = kWarpStill, c.misc2[2] = s.depthReversed ? 1.0f : 0.0f;
        c.jit[0] = s.jitter[0], c.jit[1] = s.jitter[1];
        const WarpHead& outerHead = headMode == 6 ? s.headSwapped : s.head;
        const WarpHead& focusHead = headMode == 6 ? s.focusHeadSwapped : s.focusHead;
        headConstants(c, outerHead, g.outerTan, g.vecW, g.vecH, s.texW, s.texH, s.jitter[0], s.jitter[1]);
        warp_head_removal_scale(headMode, c.hmVar[0], c.hmVar[1]);
        c.hmVar[2] = headMode != 0 ? 1.0f : 0.0f;
        if (headMode == 6)
            c.hmVar[0] = c.hmVar[1] = 1;
        ne.pushOuter = c;

        if (ne.focus) {
            WarpConstants fc = c;
            fc.size[2] = static_cast<float>(s.focusTexW), fc.size[3] = static_cast<float>(s.focusTexH);
            fc.misc[0] = s.focusScale[0], fc.misc[1] = s.focusScale[1];
            headConstants(fc, focusHead, s.focusTan, s.focusVecW, s.focusVecH, s.focusTexW, s.focusTexH, s.jitter[2],
                          s.jitter[3]);
            ne.pushFocus = fc;
            std::memcpy(c.focusTan, s.focusTan, sizeof(c.focusTan));
            for (int row = 0; row < 3; ++row) {
                float* dst = row == 0 ? c.rot0 : row == 1 ? c.rot1 : c.rot2;
                dst[0] = s.focusRotation[row * 3], dst[1] = s.focusRotation[row * 3 + 1], dst[2] = s.focusRotation[row * 3 + 2];
            }
            c.focus[0] = 1, c.focus[1] = s.focusFeather;
            c.focus[2] = static_cast<float>(s.focusTexW), c.focus[3] = static_cast<float>(s.focusTexH);
            c.jit[2] = s.jitter[2], c.jit[3] = s.jitter[3];
            if (!forInterp)
                ++w.focusWarped;
        }
        c.cnt[0] = trim_on(warpSettings.trimCounts) ? static_cast<float>(kWarpCountMaskTrimmed) : 0.0f;
        c.cnt[1] = warpSettings.disocclusionBg ? 1.0f : 0.0f;
        w.countEvery = warp_count_every(c.cnt[0] > 0 ? kWarpCountMaskTrimmed : kWarpCountMaskDefault);

        float prevOri[4] = {};
        const bool havePrevOri = forInterp
                                     ? framegen_d3d12_native_hist_orientation(e, prevRealTime, prevOri)
                                     : framegen_d3d12_native_luma_orientation(e, prevRealTime, ne.lumaW, ne.lumaH, prevOri);
        if (havePrevOri) {
            float turn[9];
            warp_turn(prevOri, s.orientation, turn);
            for (int row = 0; row < 3; ++row) {
                float* dst = row == 0 ? c.hrot0 : row == 1 ? c.hrot1 : c.hrot2;
                dst[0] = turn[row * 3], dst[1] = turn[row * 3 + 1], dst[2] = turn[row * 3 + 2];
            }
            c.hist[0] = 1, c.hist[1] = static_cast<float>(ne.lumaW), c.hist[2] = static_cast<float>(ne.lumaH);
            c.hist[3] = kWarpColourMismatch;
            if (!forInterp)
                ++w.checked;
        } else {
            c.hrot0[0] = 1, c.hrot1[1] = 1, c.hrot2[2] = 1;
            c.hist[1] = static_cast<float>(ne.lumaW), c.hist[2] = static_cast<float>(ne.lumaH);
        }
        // The head's motion to the slot (its predicted pose): drawn here, the slot's pose submitted (end_generated).
        if (!forInterp && warpSettings.head && fg.slotPoseValid && e < 2) {
            const XrPosef& p = fg.slotPose[e];
            const float slotQ[4] = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
            float rel[9];
            warp_turn(s.orientation, slotQ, rel);
            for (int row = 0; row < 3; ++row) {
                float* dst = row == 0 ? c.hrel0 : row == 1 ? c.hrel1 : c.hrel2;
                dst[0] = rel[row * 3], dst[1] = rel[row * 3 + 1], dst[2] = rel[row * 3 + 2];
            }
            float n[9];
            warp_quat_matrix(s.orientation, n);
            const float d[3] = {p.position.x - s.position[0], p.position.y - s.position[1], p.position.z - s.position[2]};
            for (int row = 0; row < 3; ++row)
                c.head[row] = n[0 * 3 + row] * d[0] + n[1 * 3 + row] * d[1] + n[2 * 3 + row] * d[2];
            c.head[3] = 1;
            const float trace = rel[0] + rel[4] + rel[8];
            const double turnDeg = std::acos(std::clamp((trace - 1.0) / 2.0, -1.0, 1.0)) * 57.29577951308232;
            const double moveMm =
                1000.0 * std::sqrt(static_cast<double>(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
            fg.current.turnDeg = std::max(fg.current.turnDeg, static_cast<float>(turnDeg));
            fg.current.moveMm = std::max(fg.current.moveMm, static_cast<float>(moveMm));
            fg.headTurnSum += turnDeg;
            fg.headTurnMax = std::max(fg.headTurnMax, turnDeg);
            fg.headMoveSum += moveMm;
            ++fg.headSlots;
        }
        s.headed = c.head[3] > 0;
        c.ui[1] = (!forInterp && fg.cover) ? 1.0f : 0.0f;
        if (ne.reactive || ne.focusReactive) {
            c.react[0] = ne.reactive ? 1.0f : 0.0f;
            c.react[1] = ne.focusReactive ? 1.0f : 0.0f;
            c.react[2] = warpSettings.reactiveThreshold;
            c.react[3] = static_cast<float>(reactive_bits());
            c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
            if (!forInterp) {
                ++w.reactiveEyes;
                w.focusReactiveEyes += ne.focusReactive ? 1 : 0;
            }
        }
        const bool outerGlass = ne.glassOpaque && ne.glassComposed;
        const bool focusGlass = ne.focusGlassOpaque && ne.focusGlassComposed;
        if (outerGlass || focusGlass) {
            c.glass[0] = outerGlass ? 1.0f : 0.0f;
            c.glass[1] = focusGlass ? 1.0f : 0.0f;
            c.glass[2] = warpSettings.glassThreshold;
            c.glass[3] = static_cast<float>(warp_glass_mode_run(warpSettings.glassMode));
            c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
            if (!forInterp) {
                ++w.glassEyes;
                w.focusGlassEyes += focusGlass ? 1 : 0;
            }
        }
        ne.warp = c;
        eyes.push_back(ne);
    }
    return !eyes.empty();
}

// Native D3D12 warp path (dedicated DIRECT queue, no D3D11On12): builds NativeD3D12WarpEye per eye and executes the
// slot through framegen_d3d12_native_warp_slot (or presents the held real frame N in Picture Perfect / Interpolate).
void copy_kept_native_d3d12() {
    KeptFrame& k = fg.kept;
    if (k.sources.empty())
        return;
    const int64_t t0 = fg_qpc_ns();
    // Picture Perfect (Interpolate): if real frame N was held when N-0.5 was submitted on the real slot, present real N
    // on this intermediate slot via a fast CopyResource (~0.1 ms GPU). On a late-frame cover, fall through to extrapolate.
    if (warpSettings.mode == FramegenMode::Interpolate && k.interpHeld && !fg.cover) {
        const XrSwapchain outChain = k.sources[0].original.swapchain;
        double slotGpuMs = -1.0;
        int outIndex = -1;
        if (framegen_d3d12_native_present_held(outChain, slotGpuMs, outIndex)) {
            k.interpHeld = false;
            for (KeptFrame::Source& s : k.sources) {
                if (s.original.swapchain == outChain) {
                    const XrRect2Di& r = s.original.imageRect;
                    auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(
                        const_cast<XrCompositionLayerBaseHeader*>(k.layers[s.layer]));
                    XrSwapchainSubImage& sub = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s.view].subImage;
                    sub.imageRect = {r.offset, {s.dstW, s.dstH}};
                    s.inPlace = true;
                    ++fg.current.eyes;
                    fg.current.genIndex = outIndex;
                }
            }
            if (slotGpuMs >= 0.0) {
                fg.gpu.lastMs = slotGpuMs;
                fg.gpu.sumMs += slotGpuMs;
                ++fg.gpu.count;
            }
            fg.copyNs += fg_qpc_ns() - t0;
            ++fg.copySlots;
            return;
        }
        k.interpHeld = false;
    }
    std::vector<KeptFrame::Source*> inPlace;
    XrSwapchain outChain = XR_NULL_HANDLE;
    std::vector<NativeD3D12WarpEye> eyes;
    if (!build_native_d3d12_eyes(k, fg.realTime, fg.previousRealTime, fg.fraction, false, inPlace, outChain, eyes))
        return;
    WarpPass& w = fg.warp;

    std::vector<uint32_t> counts(kWarpCountsTotal, 0);
    bool countsReady = false;
    uint64_t countsSeqOut = 0;
    double slotGpuMs = -1.0;
    int outIndex = -1, frameIndex = -1;
    if (framegen_d3d12_native_warp_slot(outChain, eyes.data(), eyes.size(), counts.data(), fg.ringCount, countsReady,
                                        countsSeqOut, slotGpuMs, outIndex, frameIndex)) {
        for (size_t i = 0; i < inPlace.size(); ++i) {
            KeptFrame::Source* s = inPlace[i];
            const XrRect2Di& r = s->original.imageRect;
            auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(const_cast<XrCompositionLayerBaseHeader*>(k.layers[s->layer]));
            XrSwapchainSubImage& sub = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s->view].subImage;
            sub.imageRect = {r.offset, {s->dstW, s->dstH}};
            s->inPlace = true;
            ++w.warped;
            ++w.inPlace;
            ++fg.current.eyes;
            fg.current.genIndex = outIndex;
            fg.current.frameIndex = frameIndex;
            fg.current.focusOwn += s->focusMotion12 ? 1 : 0;
            fg.current.reactive += (eyes[i].warp.react[0] > 0 || eyes[i].warp.react[1] > 0 ||
                                    eyes[i].warp.glass[0] > 0 || eyes[i].warp.glass[1] > 0)
                                       ? 1
                                       : 0;
            fg.current.colourCheck += eyes[i].warp.hist[0] > 0 ? 1 : 0;
            fg.current.headed += s->headed ? 1 : 0;
        }
        if (countsReady) {
            const uint32_t* u = counts.data();
            w.sampled += u[0];
            w.suppressed += u[1];
            w.moved += u[2];
            w.edges += u[3];
            w.held += u[4];
            w.uiHeld += u[5];
            w.focusEdges += u[10];
            w.focusSampled += u[11];
            w.reactiveHeld += u[12];
            w.focusReactiveHeld += u[13];
            w.maskCounted[0] += u[14];
            w.maskCounted[1] += u[15];
            for (unsigned g = 0; g < 8; ++g)
                w.glass[g] += u[kWarpGlassOffset + g];
            if (u[14] || u[15])
                for (int b = 0; b < 2; ++b)
                    for (int v = 1; v < 256; ++v)
                        w.maskHist[b][v] += u[kWarpHistogramOffset + b * 256 + v];
            if (fg.ringCount - countsSeqOut < static_cast<uint64_t>(Framegen::kRing)) {
                Framegen::SlotRecord& r = fg.ring[countsSeqOut % Framegen::kRing];
                r.sampled = u[0];
                r.changedOuter = u[6];
                r.changedFocus = u[7];
                r.genSum = u[8];
                r.frameSum = u[9];
            }
        }
        if (slotGpuMs >= 0.0) {
            fg.gpu.lastMs = slotGpuMs;
            fg.gpu.sumMs += slotGpuMs;
            ++fg.gpu.count;
        }
    } else {
        for (KeptFrame::Source* s : inPlace)
            s->headed = false;
        framegen_d3d12_skipped(nullptr, inPlace.size());
    }
    fg.copyNs += fg_qpc_ns() - t0;
    ++fg.copySlots;
}

void d3d11_interp_reset() { fg.warp.interp.valid = false; }

// 82% DXGI VRAM headroom guard for D3D11 Picture Perfect history allocation (same policy as framegen_d3d12.cpp).
bool d3d11_interp_vram_ok(ID3D11Device* device, uint64_t extraBytes) {
    WarpPass::InterpHist& h = fg.warp.interp;
    if (h.vramCooldown > 0) {
        --h.vramCooldown;
        return false;
    }
    if (!h.adapter3Checked) {
        h.adapter3Checked = true;
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDev))) && SUCCEEDED(dxgiDev->GetAdapter(&adapter)))
            adapter.As(&h.adapter3);
    }
    if (!h.adapter3)
        return true;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(h.adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || info.Budget == 0)
        return true;
    const uint64_t limit = info.Budget * 82 / 100;
    if (info.CurrentUsage + extraBytes > limit) {
        h.vramCooldown = 120;
        if (!h.vramTripped) {
            h.vramTripped = true;
            logf("framegen: D3D11 interp: VRAM headroom guard tripped (usage %llu MB + %llu MB > 82%% of %llu MB "
                 "budget): falling back to Lowest Latency",
                 static_cast<unsigned long long>(info.CurrentUsage >> 20),
                 static_cast<unsigned long long>(extraBytes >> 20),
                 static_cast<unsigned long long>(info.Budget >> 20));
        }
        return false;
    }
    h.vramTripped = false;
    return true;
}

DXGI_FORMAT d3d11_typeless_of(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    default: return fmt;
    }
}

void d3d11_interp_log_skip(const char* why, HRESULT hr = S_OK) {
    WarpPass::InterpHist& h = fg.warp.interp;
    if (h.loggedSkip)
        return;
    h.loggedSkip = true;
    logf("framegen: D3D11 interp: skipped (%s, hr=0x%08x): falling back to Lowest Latency", why,
         static_cast<unsigned>(hr));
}

bool d3d11_interp_ensure_hist(ID3D11Device* device, ID3D11Texture2D* frameN, DXGI_FORMAT viewFmt,
                              const unsigned (&distW)[2], const unsigned (&distH)[2], size_t eyeCount) {
    WarpPass::InterpHist& h = fg.warp.interp;
    D3D11_TEXTURE2D_DESC fd{};
    frameN->GetDesc(&fd);
    const DXGI_FORMAT texFmt = d3d11_typeless_of(fd.Format);
    const bool needColor = !h.color[0] || !h.color[1] || h.colorW != fd.Width || h.colorH != fd.Height ||
                           h.colorFmt != texFmt || h.colorViewFmt != viewFmt;
    bool needDist[2] = {false, false};
    for (size_t i = 0; i < eyeCount; ++i)
        needDist[i] = !h.dist[i] || h.distW[i] != distW[i] || h.distH[i] != distH[i];
    if (!needColor && !needDist[0] && !needDist[1])
        return true;
    uint64_t extra = 0;
    const uint64_t bpp = (viewFmt == DXGI_FORMAT_R16G16B16A16_FLOAT || viewFmt == DXGI_FORMAT_R16G16B16A16_UNORM ||
                          texFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS)
                             ? 8
                             : 4;
    if (needColor)
        extra += static_cast<uint64_t>(fd.Width) * fd.Height * bpp * 2;
    for (size_t i = 0; i < eyeCount; ++i)
        if (needDist[i])
            extra += static_cast<uint64_t>(distW[i]) * distH[i] * 2;
    if (!d3d11_interp_vram_ok(device, extra))
        return false;
    if (needColor) {
        for (int k = 0; k < 2; ++k) {
            h.color[k].Reset();
            h.colorSrv[k].Reset();
        }
        h.valid = false;
        D3D11_TEXTURE2D_DESC cd{};
        cd.Width = fd.Width, cd.Height = fd.Height, cd.MipLevels = 1, cd.ArraySize = 1;
        cd.Format = texFmt;
        cd.SampleDesc.Count = 1;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = viewFmt;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        for (int k = 0; k < 2; ++k) {
            HRESULT hr = device->CreateTexture2D(&cd, nullptr, &h.color[k]);
            if (FAILED(hr)) {
                d3d11_interp_log_skip("CreateTexture2D for hist.color failed", hr);
                h.color[0].Reset();
                h.color[1].Reset();
                h.colorSrv[0].Reset();
                h.colorSrv[1].Reset();
                return false;
            }
            hr = device->CreateShaderResourceView(h.color[k].Get(), &sv, &h.colorSrv[k]);
            if (FAILED(hr)) {
                d3d11_interp_log_skip("CreateShaderResourceView for hist.color failed", hr);
                h.color[0].Reset();
                h.color[1].Reset();
                h.colorSrv[0].Reset();
                h.colorSrv[1].Reset();
                return false;
            }
        }
        h.colorW = fd.Width, h.colorH = fd.Height, h.colorFmt = texFmt, h.colorViewFmt = viewFmt;
    }
    for (size_t i = 0; i < eyeCount; ++i) {
        if (!needDist[i])
            continue;
        h.dist[i].Reset();
        h.distRtv[i].Reset();
        h.distSrv[i].Reset();
        h.valid = false;
        D3D11_TEXTURE2D_DESC dd{};
        dd.Width = distW[i], dd.Height = distH[i], dd.MipLevels = 1, dd.ArraySize = 1;
        dd.Format = DXGI_FORMAT_R16_FLOAT;
        dd.SampleDesc.Count = 1;
        dd.Usage = D3D11_USAGE_DEFAULT;
        dd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = device->CreateTexture2D(&dd, nullptr, &h.dist[i]);
        if (SUCCEEDED(hr))
            hr = device->CreateRenderTargetView(h.dist[i].Get(), nullptr, &h.distRtv[i]);
        if (SUCCEEDED(hr))
            hr = device->CreateShaderResourceView(h.dist[i].Get(), nullptr, &h.distSrv[i]);
        if (FAILED(hr)) {
            d3d11_interp_log_skip("CreateTexture2D/RTV/SRV for hist.dist failed", hr);
            h.dist[i].Reset();
            h.distRtv[i].Reset();
            h.distSrv[i].Reset();
            return false;
        }
        h.distW[i] = distW[i], h.distH[i] = distH[i];
    }
    return true;
}

// D3D11 Picture Perfect (Interpolate) on the real slot: when N-1 is in history, renders midpoint N-0.5 into the next
// output chain image and releases it so next.EndFrame presents N-0.5; always updates history in-place with real frame N.
bool d3d11_interp_present(KeptFrame& k, XrTime displayTime) {
    ID3D11Device* device = session_device();
    if (!device || framegen_d3d12_active())
        return false;
    std::vector<KeptFrame::Source*> inPlace;
    for (KeptFrame::Source& s : k.sources)
        if (s.warp && s.original.imageArrayIndex == 0 && s.image)
            inPlace.push_back(&s);
    if (inPlace.empty() || inPlace.size() > 2)
        return false;
    const XrSwapchain out = inPlace[0]->original.swapchain;
    ID3D11Texture2D* frameN = inPlace[0]->image.Get();
    for (const KeptFrame::Source* s : inPlace)
        if (s->original.swapchain != out || s->image.Get() != frameN) {
            d3d11_interp_log_skip("eyes do not share one composed output image");
            return false;
        }
    if (!warp_ready(device) || !fg.warp.distPs || !fg.warp.interpPs) {
        d3d11_interp_log_skip("dist_ps or interp_ps shader not ready");
        return false;
    }
    unsigned distW[2] = {1, 1}, distH[2] = {1, 1};
    for (size_t i = 0; i < inPlace.size(); ++i) {
        const int ei = inPlace[i]->view & 1;
        distW[ei] = std::max(1u, (static_cast<unsigned>(inPlace[i]->geometry.outW) + 3u) / 4u);
        distH[ei] = std::max(1u, (static_cast<unsigned>(inPlace[i]->geometry.outH) + 3u) / 4u);
    }
    const DXGI_FORMAT viewFmt = static_cast<DXGI_FORMAT>(inPlace[0]->format);
    if (!d3d11_interp_ensure_hist(device, frameN, viewFmt, distW, distH, inPlace.size()))
        return false;

    WarpPass& w = fg.warp;
    WarpPass::InterpHist& h = w.interp;
    const int prevSlot = h.cur & 1;
    const int nextSlot = 1 - prevSlot;
    const bool prevValid =
        h.valid && h.color[prevSlot] && h.colorSrv[prevSlot] && h.realTime > 0 && h.realTime != displayTime;

    ID3D11Texture2D* target = nullptr;
    if (prevValid) {
        target = v4d3d11_framegen_acquire_any(out);
        if (!target) {
            d3d11_interp_log_skip("v4d3d11_framegen_acquire_any returned null on real slot");
            return false;
        }
    }

    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;
    const int timing = prevValid ? gpu_timing_start(fg.gpu, device, context.Get()) : -1;

    // Copy real frame N into nextSlot FIRST so reading real N and overwriting target (even if target == frameN) has
    // zero read/write hazard, while prevSlot still holds real N-1.
    context->CopyResource(h.color[nextSlot].Get(), frameN);

    d3d11_state::Spec spec;
    spec.parts = d3d11_state::kAll;
    spec.vsCb = spec.psCb = spec.csCb = {0, D3D11StateGuard::kCbs};
    spec.vsSrv = spec.psSrv = spec.csSrv = {0, D3D11StateGuard::kSrvs};
    spec.vsSamplers = spec.psSamplers = spec.csSamplers = {0, D3D11StateGuard::kSamplers};
    spec.csUavs = {0, D3D11StateGuard::kUavs};
    spec.instances = true;
    spec.emptyRects = true;
    spec.unbindFirst = true;
    D3D11StateGuard guard(context.Get(), spec);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->RSSetState(nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);
    context->PSSetSamplers(0, 1, w.sampler.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, w.constants.GetAddressOf());
    context->VSSetShader(w.vs.Get(), nullptr, 0);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const auto make_eye_constants = [&](const KeptFrame::Source& s, int ei, bool focus, WarpConstants& c) {
        c = {};
        D3D11_TEXTURE2D_DESC sd{};
        s.image->GetDesc(&sd);
        const WarpGeometry& g = s.geometry;
        const auto scale = warp_vector_scale(g);
        const WarpThresholds thr = warp_thresholds(warpSettings.suppression);
        std::memcpy(c.outTan, g.outTan, sizeof(c.outTan));
        std::memcpy(c.outerTan, g.outerTan, sizeof(c.outerTan));
        c.size[0] = g.outW, c.size[1] = g.outH;
        c.size[2] = static_cast<float>(s.texW), c.size[3] = static_cast<float>(s.texH);
        c.src[0] = static_cast<float>(s.original.imageRect.offset.x);
        c.src[1] = static_cast<float>(s.original.imageRect.offset.y);
        c.src[2] = static_cast<float>(sd.Width), c.src[3] = static_cast<float>(sd.Height);
        c.dst[0] = static_cast<float>(s.original.imageRect.offset.x);
        c.dst[1] = static_cast<float>(s.original.imageRect.offset.y);
        c.dst[2] = g.outW * static_cast<float>(warpSettings.motionLimitPercent) / 100.0f;
        c.dst[3] = 0.5f;
        c.dsz[0] = static_cast<float>(s.dstW), c.dsz[1] = static_cast<float>(s.dstH);
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio;
        c.thr[3] = warpSettings.softBlend ? 1.0f : 0.0f;
        c.misc[0] = scale.x, c.misc[1] = scale.y;
        c.misc[2] = static_cast<float>(warpSettings.debug), c.misc[3] = s.depthTerms[0];
        c.misc2[0] = s.depthTerms[1], c.misc2[1] = kWarpStill, c.misc2[2] = s.depthReversed ? 1.0f : 0.0f;
        c.jit[0] = s.jitter[0], c.jit[1] = s.jitter[1];
        const auto headConstants = [](WarpConstants& k, const WarpHead& hd, const float (&tan)[4], float vecW,
                                      float vecH, unsigned texW, unsigned texH, float jx, float jy) {
            k.hmMisc[0] = hd.on && texW && texH && vecW > 0 && vecH > 0 ? 1.0f : 0.0f;
            if (k.hmMisc[0] <= 0)
                return;
            for (int r = 0; r < 3; ++r) {
                float* row = r == 0 ? k.hm0 : r == 1 ? k.hm1 : k.hm2;
                row[0] = hd.turn[r * 3], row[1] = hd.turn[r * 3 + 1], row[2] = hd.turn[r * 3 + 2], row[3] = hd.move[r];
            }
            std::memcpy(k.hmTan, tan, sizeof(k.hmTan));
            std::memcpy(k.hmPrev, hd.prevTan, sizeof(k.hmPrev));
            k.hmSize[0] = vecW / static_cast<float>(texW), k.hmSize[1] = vecH / static_cast<float>(texH);
            k.hmSize[2] = vecW, k.hmSize[3] = vecH;
            k.hmMisc[1] = jx, k.hmMisc[2] = jy;
        };
        const int headMode = warpSettings.headRemoval;
        const WarpHead& outerHead = headMode == 6 ? s.headSwapped : s.head;
        headConstants(c, outerHead, g.outerTan, g.vecW, g.vecH, s.texW, s.texH, s.jitter[0], s.jitter[1]);
        warp_head_removal_scale(headMode, c.hmVar[0], c.hmVar[1]);
        c.hmVar[2] = headMode != 0 ? 1.0f : 0.0f;
        if (headMode == 6)
            c.hmVar[0] = c.hmVar[1] = 1;
        if (focus) {
            std::memcpy(c.focusTan, s.focusTan, sizeof(c.focusTan));
            for (int r = 0; r < 3; ++r) {
                float* row = r == 0 ? c.rot0 : r == 1 ? c.rot1 : c.rot2;
                row[0] = s.focusRotation[r * 3], row[1] = s.focusRotation[r * 3 + 1],
                row[2] = s.focusRotation[r * 3 + 2];
            }
            c.focus[0] = 1, c.focus[1] = s.focusFeather;
            c.focus[2] = static_cast<float>(s.focusTexW), c.focus[3] = static_cast<float>(s.focusTexH);
            c.jit[2] = s.jitter[2], c.jit[3] = s.jitter[3];
        }
        c.cnt[0] = trim_on(warpSettings.trimCounts) ? static_cast<float>(kWarpCountMaskTrimmed) : 0.0f;
        c.cnt[1] = warpSettings.disocclusionBg ? 1.0f : 0.0f;
        w.countEvery = warp_count_every(c.cnt[0] > 0 ? kWarpCountMaskTrimmed : kWarpCountMaskDefault);
        float turn[9];
        warp_turn(h.orientation[ei], s.orientation, turn);
        for (int r = 0; r < 3; ++r) {
            float* row = r == 0 ? c.hrot0 : r == 1 ? c.hrot1 : c.hrot2;
            row[0] = turn[r * 3], row[1] = turn[r * 3 + 1], row[2] = turn[r * 3 + 2];
        }
        c.hist[0] = prevValid ? 1.0f : 0.0f;
        c.hist[1] = static_cast<float>(distW[ei]), c.hist[2] = static_cast<float>(distH[ei]);
        c.hist[3] = kWarpColourMismatch;
    };

    WarpConstants eyeC[2]{};
    bool eyeFocus[2] = {false, false};
    if (prevValid) {
        warp_counts_read(context.Get());
        static const uint32_t zero[kWarpCountsTotal] = {};
        context->UpdateSubresource(w.counts.Get(), 0, nullptr, zero, 0, 0);
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> outRtv = cached_rtv(device, target, inPlace[0]->format);
        bool drewAll = h.colorSrv[nextSlot] && outRtv;
        for (size_t i = 0; i < inPlace.size() && drewAll; ++i) {
            const KeptFrame::Source& s = *inPlace[i];
            const int ei = s.view & 1;
            const bool focus = s.focusMotion && s.focusDepth && push_map(device, 2 + ei, s.focusTexW, s.focusTexH);
            if (!push_map(device, ei, s.texW, s.texH)) {
                drewAll = false;
                break;
            }
            eyeFocus[i] = focus;
            make_eye_constants(s, ei, focus, eyeC[i]);
            WarpConstants& c = eyeC[i];
            draw_push(context.Get(), ei, c, s.motion.Get(), s.depth.Get());
            if (focus) {
                WarpConstants fc = c;
                fc.size[2] = static_cast<float>(s.focusTexW), fc.size[3] = static_cast<float>(s.focusTexH);
                fc.misc[0] = s.focusScale[0], fc.misc[1] = s.focusScale[1];
                const int headMode = warpSettings.headRemoval;
                const WarpHead& fh = headMode == 6 ? s.focusHeadSwapped : s.focusHead;
                fc.hmMisc[0] = fh.on && s.focusTexW && s.focusTexH && s.focusVecW > 0 && s.focusVecH > 0 ? 1.0f : 0.0f;
                if (fc.hmMisc[0] > 0) {
                    for (int r = 0; r < 3; ++r) {
                        float* row = r == 0 ? fc.hm0 : r == 1 ? fc.hm1 : fc.hm2;
                        row[0] = fh.turn[r * 3], row[1] = fh.turn[r * 3 + 1], row[2] = fh.turn[r * 3 + 2],
                        row[3] = fh.move[r];
                    }
                    std::memcpy(fc.hmTan, s.focusTan, sizeof(fc.hmTan));
                    std::memcpy(fc.hmPrev, fh.prevTan, sizeof(fc.hmPrev));
                    fc.hmSize[0] = s.focusVecW / static_cast<float>(s.focusTexW);
                    fc.hmSize[1] = s.focusVecH / static_cast<float>(s.focusTexH);
                    fc.hmSize[2] = s.focusVecW, fc.hmSize[3] = s.focusVecH;
                    fc.hmMisc[1] = s.jitter[2], fc.hmMisc[2] = s.jitter[3];
                }
                draw_push(context.Get(), 2 + ei, fc, s.focusMotion.Get(), s.focusDepth.Get());
                ++w.focusWarped;
            }
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> uiSrv;
            if (s.uiMask)
                uiSrv = cached_srv(device, s.uiMask.Get(), DXGI_FORMAT_R8_UNORM);
            if (uiSrv) {
                c.ui[0] = 1;
                std::memcpy(c.uiOuter, s.uiOuter, sizeof(c.uiOuter));
                std::memcpy(c.uiFocus, s.uiFocus, sizeof(c.uiFocus));
                ++w.uiMasked;
            }
            const bool focusReactive = focus && s.focusReactive;
            if (s.reactive || focusReactive) {
                c.react[0] = s.reactive ? 1.0f : 0.0f;
                c.react[1] = focusReactive ? 1.0f : 0.0f;
                c.react[2] = warpSettings.reactiveThreshold;
                c.react[3] = static_cast<float>(reactive_bits());
                c.react2[0] = warpSettings.debugReactive ? 1.0f : 0.0f;
                ++w.reactiveEyes;
                w.focusReactiveEyes += focusReactive ? 1 : 0;
            }
            const bool outerGlass = s.glassOpaque && s.glassComposed;
            const bool focusGlass = focus && s.focusGlassOpaque && s.focusGlassComposed;
            if (outerGlass || focusGlass) {
                c.glass[0] = outerGlass ? 1.0f : 0.0f;
                c.glass[1] = focusGlass ? 1.0f : 0.0f;
                c.glass[2] = warpSettings.glassThreshold;
                c.glass[3] = static_cast<float>(warp_glass_mode_run(warpSettings.glassMode));
                ++w.glassEyes;
                w.focusGlassEyes += focusGlass ? 1 : 0;
            }
            context->UpdateSubresource(w.constants.Get(), 0, nullptr, &c, 0, 0);
            const D3D11_VIEWPORT vp{static_cast<float>(s.original.imageRect.offset.x),
                                    static_cast<float>(s.original.imageRect.offset.y), static_cast<float>(s.dstW),
                                    static_cast<float>(s.dstH), 0, 1};
            context->RSSetViewports(1, &vp);
            ID3D11UnorderedAccessView* uavs[1] = {w.countsUav.Get()};
            context->OMSetRenderTargetsAndUnorderedAccessViews(1, outRtv.GetAddressOf(), nullptr, 1, 1, uavs, nullptr);
            ID3D11ShaderResourceView* in[15] = {
                h.colorSrv[nextSlot].Get(), w.pushSrv[ei].Get(), s.depth.Get(), focus ? w.pushSrv[2 + ei].Get() : nullptr,
                focus ? s.focusDepth.Get() : nullptr, nullptr, uiSrv.Get(), s.reactive.Get(),
                focusReactive ? s.focusReactive.Get() : nullptr, outerGlass ? s.glassOpaque.Get() : nullptr,
                outerGlass ? s.glassComposed.Get() : nullptr, focusGlass ? s.focusGlassOpaque.Get() : nullptr,
                focusGlass ? s.focusGlassComposed.Get() : nullptr, h.colorSrv[prevSlot].Get(), h.distSrv[ei].Get()};
            context->PSSetShaderResources(0, 15, in);
            context->PSSetShader(w.interpPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[15] = {};
            context->PSSetShaderResources(0, 15, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }
        if (drewAll && !w.pending[w.next]) {
            context->CopyResource(w.read[w.next].Get(), w.counts.Get());
            w.readSeq[w.next] = fg.ringCount;
            w.pending[w.next] = true;
            w.next = (w.next + 1) % WarpPass::kReads;
        }
        if (drewAll) {
            w.warped += inPlace.size();
            w.inPlace += inPlace.size();
        }
    }

    // Update quarter-res linear distance per eye and advance cur to nextSlot (already holds real frame N).
    for (size_t i = 0; i < inPlace.size(); ++i) {
        const KeptFrame::Source& s = *inPlace[i];
        const int ei = s.view & 1;
        if (!prevValid) {
            eyeFocus[i] = s.focusMotion && s.focusDepth != nullptr;
            make_eye_constants(s, ei, eyeFocus[i], eyeC[i]);
        }
        WarpConstants dc = eyeC[i];
        dc.hist[1] = static_cast<float>(distW[ei]), dc.hist[2] = static_cast<float>(distH[ei]);
        context->UpdateSubresource(w.constants.Get(), 0, nullptr, &dc, 0, 0);
        const D3D11_VIEWPORT dvp{0, 0, static_cast<float>(distW[ei]), static_cast<float>(distH[ei]), 0, 1};
        context->RSSetViewports(1, &dvp);
        context->OMSetRenderTargets(1, h.distRtv[ei].GetAddressOf(), nullptr);
        ID3D11ShaderResourceView* din[5] = {nullptr, nullptr, s.depth.Get(), nullptr,
                                            eyeFocus[i] ? s.focusDepth.Get() : nullptr};
        context->PSSetShaderResources(0, 5, din);
        context->PSSetShader(w.distPs.Get(), nullptr, 0);
        context->Draw(3, 0);
        ID3D11ShaderResourceView* dnone[5] = {};
        context->PSSetShaderResources(0, 5, dnone);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        std::memcpy(h.orientation[ei], s.orientation, sizeof(s.orientation));
    }
    h.cur = nextSlot;
    h.realTime = displayTime;
    h.valid = true;

    if (prevValid) {
        gpu_timing_end(fg.gpu, context.Get(), timing);
        v4d3d11_framegen_release(out);
        if (!h.loggedActive) {
            h.loggedActive = true;
            logf("framegen: D3D11 interp: active (%ux%u, texFmt %u, viewFmt %u, dist %ux%u)", h.colorW, h.colorH,
                 static_cast<unsigned>(h.colorFmt), static_cast<unsigned>(h.colorViewFmt), distW[0], distH[0]);
        }
        return true;
    }
    return false;
}

// D3D11 Picture Perfect (Interpolate) on the intermediate slot: copies held real frame N into the output chain.
bool d3d11_present_held(KeptFrame& k) {
    WarpPass::InterpHist& h = fg.warp.interp;
    const int curSlot = h.cur & 1;
    if (!h.valid || !h.color[curSlot])
        return false;
    ID3D11Device* device = session_device();
    if (!device)
        return false;
    XrSwapchain out = XR_NULL_HANDLE;
    size_t count = 0;
    for (const KeptFrame::Source& s : k.sources) {
        if (s.warp && s.original.imageArrayIndex == 0 && s.image) {
            if (out == XR_NULL_HANDLE)
                out = s.original.swapchain;
            else if (s.original.swapchain != out)
                return false;
            ++count;
        }
    }
    if (out == XR_NULL_HANDLE)
        return false;
    ID3D11Texture2D* target = v4d3d11_framegen_acquire(out);
    if (!target)
        return false;
    const int64_t t0 = fg_qpc_ns();
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;
    const int timing = gpu_timing_start(fg.gpu, device, context.Get());
    context->CopyResource(target, h.color[curSlot].Get());
    gpu_timing_end(fg.gpu, context.Get(), timing);
    v4d3d11_framegen_release(out);
    fg.copied += count;
    fg.copyNs += fg_qpc_ns() - t0;
    ++fg.copySlots;
    return true;
}

// The kept frame's projection views copied into the layer's own chains, pointed at them (a view that can't be:
// left on its own chain's last image). Under fg.mutex, on the game's thread.
void copy_kept(XrSession session) {
    if (framegen_d3d12_native_active()) {
        copy_kept_native_d3d12();
        return;
    }
    KeptFrame& k = fg.kept;
    if (k.sources.empty())
        return;
    // D3D11 Picture Perfect (Interpolate): present held real frame N on the intermediate slot (falls back to
    // extrapolation on a late-frame cover or if history was reset).
    if (!framegen_d3d12_active() && warpSettings.mode == FramegenMode::Interpolate && k.interpHeld && !fg.cover) {
        if (d3d11_present_held(k))
            return;
    }
    ID3D11Device* device = session_device();
    if (!device) {
        fg.copyFallbacks += k.sources.size();
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;  // the game adapter's context hooks don't take the layer's copies for the game's
    const bool on12 = framegen_d3d12_active();
    // The slot's parts timed (the D3D12 backend: its own context; framegen: cost), from before the inputs' acquire.
    if (on12) {
        const Fg12Own own(kFg12OwnCost);  // (D3D11On12: the multi-view service passes its D3D12 work through)
        cost_begin(device, context.Get());
    }
    const bool trimFlush = on12 && trim_on(warpSettings.trimFlush);
    const bool trimGuard = on12 && trim_on(warpSettings.trimGuard);
    if (on12) {  // D3D12: what the slot reads, acquired for the D3D11 work (framegen_d3d12.h)
        std::vector<ID3D11Resource*> used;
        for (const KeptFrame::Source& s : k.sources) {
            used.push_back(s.image.Get());
            for (ID3D11ShaderResourceView* v : {s.motion.Get(), s.depth.Get(), s.focusMotion.Get(), s.focusDepth.Get(),
                                                s.reactive.Get(), s.focusReactive.Get(), s.glassOpaque.Get(),
                                                s.glassComposed.Get(), s.focusGlassOpaque.Get(), s.focusGlassComposed.Get()})
                if (v) {
                    Microsoft::WRL::ComPtr<ID3D11Resource> r;
                    v->GetResource(&r);
                    used.push_back(r.Get());  // (held by the view)
                }
        }
        framegen_d3d12_slot_begin(used);
    }
    const int64_t t0 = fg_qpc_ns();
    const int timing = gpu_timing_start(fg.gpu, device, context.Get());
    // The extrapolation: under a guard of the game's state (its draws on the game's context), its counts zeroed.
    bool anyWarp = false;
    for (const KeptFrame::Source& s : k.sources)
        anyWarp |= s.warp;
    anyWarp = anyWarp && warp_ready(device);
    std::optional<D3D11StateGuard> guard;
    if (anyWarp && trimGuard) {
        // framegen_trim_guard: the D3D11On12 context is the layer's own (nothing of the game's on it): cleared, not
        // saved and restored.
        context->ClearState();
        warp_counts_read(context.Get());
        static const uint32_t zero[kWarpCountsTotal] = {};
        context->UpdateSubresource(fg.warp.counts.Get(), 0, nullptr, zero, 0, 0);
    } else if (anyWarp) {
        d3d11_state::Spec spec;
        spec.parts = d3d11_state::kAll;
        spec.vsCb = spec.psCb = spec.csCb = {0, D3D11StateGuard::kCbs};
        spec.vsSrv = spec.psSrv = spec.csSrv = {0, D3D11StateGuard::kSrvs};
        spec.vsSamplers = spec.psSamplers = spec.csSamplers = {0, D3D11StateGuard::kSamplers};
        spec.csUavs = {0, D3D11StateGuard::kUavs};
        spec.instances = true;
        spec.emptyRects = true;
        spec.unbindFirst = true;
        guard.emplace(context.Get(), spec);
        context->GSSetShader(nullptr, nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        context->RSSetState(nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->OMSetDepthStencilState(nullptr, 0);
        warp_counts_read(context.Get());
        static const uint32_t zero[kWarpCountsTotal] = {};  // the whole counts buffer (counters and histogram)
        context->UpdateSubresource(fg.warp.counts.Get(), 0, nullptr, zero, 0, 0);
    }
    // The composed eyes warped in place: into the output chain's next image, each at its place there, from the image
    // frame N composed (the chain's last released: a round robin never hands it out next). No chain of the layer's own
    // for them (~0.8 GB less at a 130% output).
    std::vector<KeptFrame::Source*> inPlace;
    if (anyWarp)
        for (KeptFrame::Source& s : k.sources)
            if (s.warp && s.original.imageArrayIndex == 0)
                inPlace.push_back(&s);
    // The slot's last GPU commands: this slot's counts copied for their read-back, the timers ended. Once; with
    // framegen_trim_flush before the output's release (its flush then the slot's only one), else at the slot's end.
    bool finished = false;
    const auto finish = [&] {
        if (finished)
            return;
        finished = true;
        if (anyWarp) {  // this slot's counts, read back a few slots on
            WarpPass& w = fg.warp;
            if (!w.pending[w.next]) {
                context->CopyResource(w.read[w.next].Get(), w.counts.Get());
                w.readSeq[w.next] = fg.ringCount;  // this slot's ring entry (ring_add after the runtime's xrEndFrame)
                w.pending[w.next] = true;
                w.next = (w.next + 1) % WarpPass::kReads;
            }
        }
        cost_mark(kCostCounts);
        gpu_timing_end(fg.gpu, context.Get(), timing);
        cost_end();
    };
    if (!inPlace.empty()) {
        const XrSwapchain out = inPlace[0]->original.swapchain;
        ID3D11Texture2D* target = nullptr;
        bool sameChain = true;
        for (const KeptFrame::Source* s : inPlace)
            sameChain &= s->original.swapchain == out;
        if (sameChain && (target = on12 ? framegen_d3d12_acquire(out) : v4d3d11_framegen_acquire(out)) != nullptr) {
            cost_mark(kCostSetup);
            for (KeptFrame::Source* s : inPlace) {
                const XrRect2Di& r = s->original.imageRect;
                if (!warp_draw(device, context.Get(), *s, target, s->format, r.offset.x, r.offset.y)) {
                    // Frame N's eye copied to its place instead: the chain's next image is what the runtime shows now.
                    const D3D11_BOX box{static_cast<UINT>(r.offset.x), static_cast<UINT>(r.offset.y), 0,
                                        static_cast<UINT>(r.offset.x + r.extent.width),
                                        static_cast<UINT>(r.offset.y + r.extent.height), 1};
                    context->CopySubresourceRegion(target, 0, static_cast<UINT>(r.offset.x),
                                                   static_cast<UINT>(r.offset.y), 0, s->image.Get(), 0, &box);
                    ++fg.warp.unwarped;
                    s->inPlace = true;  // its view keeps its rect, in the same chain
                    if (on12)
                        framegen_d3d12_in_place(false);
                    continue;
                }
                auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(const_cast<XrCompositionLayerBaseHeader*>(k.layers[s->layer]));
                XrSwapchainSubImage& sub = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s->view].subImage;
                sub.imageRect = {r.offset, {s->dstW, s->dstH}};  // the same chain, its next image
                s->inPlace = true;
                ++fg.warp.inPlace;
                if (on12)
                    framegen_d3d12_in_place(true);
            }
            if (on12 && trimFlush)
                finish();  // the slot's last commands go with the release's flush (framegen_trim_flush)
            if (on12)
                framegen_d3d12_release(out);  // the slot's work flushed to the game's queue first
            else
                v4d3d11_framegen_release(out);
        } else if (on12) {
            framegen_d3d12_skipped(sameChain ? nullptr : "the eyes in more than one chain", inPlace.size());
            for (KeptFrame::Source* s : inPlace)
                s->inPlace = true;  // counted here, not again below
        }
    }
    // D3D12: no swapchain of the layer's own (it would be a D3D11 one): a view not drawn in place is frame N's again.
    if (on12)
        for (const KeptFrame::Source& s : k.sources)
            if (!s.inPlace)
                framegen_d3d12_skipped(s.warp ? "the warp not ready (its shaders or resources)"
                                              : "no vectors of its frame (none from the game's mod, or not fresh)");
    // Per format: the views side by side.
    std::vector<int64_t> formats;
    for (const KeptFrame::Source& s : k.sources)
        if (!s.inPlace && std::find(formats.begin(), formats.end(), s.format) == formats.end())
            formats.push_back(s.format);
    for (const int64_t format : on12 ? std::vector<int64_t>{} : formats) {
        uint32_t w = 0, h = 0;
        std::vector<KeptFrame::Source*> group;
        for (KeptFrame::Source& s : k.sources) {
            if (s.format != format || s.inPlace)
                continue;
            D3D11_TEXTURE2D_DESC desc;
            s.image->GetDesc(&desc);
            const XrRect2Di& r = s.original.imageRect;
            const bool fits = desc.SampleDesc.Count == 1 && r.offset.x >= 0 && r.offset.y >= 0 && r.extent.width > 0 &&
                              r.extent.height > 0 && static_cast<UINT>(r.offset.x + r.extent.width) <= desc.Width &&
                              static_cast<UINT>(r.offset.y + r.extent.height) <= desc.Height &&
                              s.original.imageArrayIndex < desc.ArraySize;
            if (!fits) {
                ++fg.copyFallbacks;
                continue;
            }
            group.push_back(&s);
            const bool warps = anyWarp && s.warp;  // warped at its native size; else copied as it is
            w += static_cast<uint32_t>(warps ? s.dstW : r.extent.width);
            h = std::max(h, static_cast<uint32_t>(warps ? s.dstH : r.extent.height));
        }
        if (group.empty())
            continue;
        OwnChain* c = own_chain(session, format, w, h);
        uint32_t index = 0;
        if (!c || acquire_wait(c->chain, c->pending, kImageWaitNs, kImageWaitTries, index, "framegen: image wait") !=
                      XR_SUCCESS) {
            fg.copyFallbacks += group.size();
            continue;
        }
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (index >= c->images.size()) {
            next.ReleaseSwapchainImage(c->chain, &release);
            fg.copyFallbacks += group.size();
            continue;
        }
        int32_t x = 0;
        for (KeptFrame::Source* s : group) {
            D3D11_TEXTURE2D_DESC desc;
            s->image->GetDesc(&desc);
            const XrRect2Di& r = s->original.imageRect;
            const D3D11_BOX box{static_cast<UINT>(r.offset.x), static_cast<UINT>(r.offset.y), 0,
                                static_cast<UINT>(r.offset.x + r.extent.width),
                                static_cast<UINT>(r.offset.y + r.extent.height), 1};
            const bool warped = anyWarp && s->warp && warp_draw(device, context.Get(), *s, c->images[index], format, x, 0);
            if (!warped) {
                context->CopySubresourceRegion(c->images[index], 0, static_cast<UINT>(x), 0, 0, s->image.Get(),
                                               D3D11CalcSubresource(0, s->original.imageArrayIndex, desc.MipLevels), &box);
                if (anyWarp && s->warp)
                    ++fg.warp.unwarped;
            }
            auto* proj = reinterpret_cast<XrCompositionLayerProjection*>(const_cast<XrCompositionLayerBaseHeader*>(k.layers[s->layer]));
            XrSwapchainSubImage& sub = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s->view].subImage;
            sub.swapchain = c->chain;
            const XrExtent2Di extent = warped ? XrExtent2Di{s->dstW, s->dstH} : r.extent;
            sub.imageRect = {{x, 0}, extent};
            sub.imageArrayIndex = 0;
            x += extent.width;
            c->idleSlots = 0;
            ++fg.copied;
        }
        next.ReleaseSwapchainImage(c->chain, &release);
    }
    if (!finished)
        cost_mark(kCostRelease);  // (the release before the flush, when the slot's commands come after it)
    finish();
    // D3D12: anything still acquired released, the rest of the slot flushed (framegen_trim_flush: no flush when nothing
    // came after the release's own)
    framegen_d3d12_slot_end(trimFlush);
    fg.copyNs += fg_qpc_ns() - t0;
    ++fg.copySlots;
}

// The slot between: the kept frame copied and submitted at `displayTime`. Under fg.mutex.
// A slot's change of frame N's image, as the ring line prints it.
std::string changed_text(const Framegen::SlotRecord& r) {
    if (r.sampled <= 0)
        return "not read";
    char t[96];
    std::snprintf(t, sizeof(t), "%.2f%% (periphery %.2f%%, focus box %.2f%% of all counted)",
                  100.0 * static_cast<double>(r.changedOuter + r.changedFocus) / static_cast<double>(r.sampled),
                  100.0 * static_cast<double>(r.changedOuter) / static_cast<double>(r.sampled),
                  100.0 * static_cast<double>(r.changedFocus) / static_cast<double>(r.sampled));
    return t;
}

// One slot's record as a log line.
void log_slot(const char* why, const Framegen::SlotRecord& r) {
    const auto ms = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
    if (r.missed) {
        logf("framegen %s: t %lld ms: missed slot (nothing generated); frame N shown at %.2f ms, N-1 %.2f ms before it",
             why, static_cast<long long>(r.atMs), ms(r.real), ms(r.real - r.previousReal));
        return;
    }
    logf("framegen %s%s: t %lld ms: slot %.2f ms past frame N (N-1 -> N %.2f ms by display, %.2f ms by the game's frame "
         "starts); fraction %.3f (by display %.3f); head %.2f deg, %.1f mm; eyes %d (focus's own vectors %d, UI mask %d, "
         "colour check %d, head drawn %d, reactive mask %d); slot GPU %.2f ms; changed %s; submitted %.2f ms after its "
         "wake-up (frame N %.2f), the runtime's next slot %.2f periods on; images: into %d from frame N's %d, sums %llu / %llu",
         why, r.cover ? " (a late-frame cover)" : "", static_cast<long long>(r.atMs), ms(r.slot - r.real),
         ms(r.real - r.previousReal), ms(r.gameIntervalNs),
         r.fraction, r.displayFraction, r.turnDeg, r.moveMm, r.eyes, r.focusOwn, r.uiMask, r.colourCheck, r.headed, r.reactive,
         r.slotGpuMs, changed_text(r).c_str(), r.afterWakeMs, r.realAfterWakeMs, r.nextPeriods, r.genIndex, r.frameIndex,
         static_cast<unsigned long long>(r.genSum), static_cast<unsigned long long>(r.frameSum));
}

// Into the ring; an odd one (a fraction 0.1 off a half, by display or used; a head turn over 2 degrees) logged at once,
// the first kOddLogged of the session.
void ring_add(const Framegen::SlotRecord& r) {
    fg.ring[fg.ringCount % Framegen::kRing] = r;
    fg.ringNext = static_cast<int>((fg.ringCount + 1) % Framegen::kRing);
    ++fg.ringCount;
    constexpr int kOddLogged = 50;
    const bool odd = !r.missed && !r.cover &&
                     (std::fabs(r.fraction - 0.5f) > 0.1f || std::fabs(r.displayFraction - 0.5f) > 0.1f || r.turnDeg > 2.0f);
    if (odd && fg.oddLogged < kOddLogged) {
        ++fg.oddLogged;
        log_slot("odd slot", r);
    }
}

XrResult end_generated(XrSession session, XrTime displayTime) {
    const float displayFraction = warp_fraction(displayTime, fg.realTime, fg.previousRealTime);
    const int64_t rawBeginInterval =
        fg.beginNs > fg.previousBeginNs && fg.previousBeginNs > 0 ? fg.beginNs - fg.previousBeginNs : 0;
    const int64_t medianBegin = fg.beginIntervals.median();
    float modFrameTimeMs = 0;
    for (const KeptFrame::Source& s : fg.kept.sources)
        if (s.warp && s.frameTimeMs > 0) {
            modFrameTimeMs = s.frameTimeMs;
            break;
        }
    const int64_t gameInterval = warp_game_interval_ns(modFrameTimeMs, medianBegin > 0 ? medianBegin : rawBeginInterval);
    if (!fg.frameTimeSourceLogged && gameInterval > 0) {
        fg.frameTimeSourceLogged = true;
        logf("framegen: push fraction step source: %s (%.2f ms)",
             modFrameTimeMs >= 2.0f && modFrameTimeMs <= 100.0f ? "mod frameTimeMs" : "5-frame median of xrBeginFrame",
             static_cast<double>(gameInterval) / 1e6);
    }
    // A late-frame cover (the pacer's): the slot past the one right after frame N's display time.
    const int64_t period = fg.osdPeriodNs.load(std::memory_order_relaxed);
    const int64_t slotPast = fg.realTime > 0 ? displayTime - fg.realTime : 0;
    fg.cover = period > 0 && slotPast > period + period / 2;
    fg.fraction = fg.cover                    ? warp_fraction_cover(slotPast, gameInterval)
                  : warpSettings.gameFraction ? warp_fraction_game(slotPast, gameInterval)
                                              : displayFraction;
    frame_latency_generated(displayTime, fg.beginNs, static_cast<int64_t>(fg.fraction * static_cast<double>(gameInterval)));
    if (fg.cover) {
        ++fg.coverSlots;
        fg.coverFractionSum += fg.fraction;
        fg.coverAt = displayTime;
    }
    fg.current = Framegen::SlotRecord{};
    fg.current.slot = displayTime;
    fg.current.real = fg.realTime;
    fg.current.previousReal = fg.previousRealTime;
    fg.current.gameIntervalNs = gameInterval;
    fg.current.fraction = fg.fraction;
    fg.current.displayFraction = displayFraction;
    fg.current.cover = fg.cover;
    fg.warp.fractionSum += fg.fraction;
    fg.warp.fractionMin = std::min(fg.warp.fractionMin, static_cast<double>(fg.fraction));
    fg.warp.fractionMax = std::max(fg.warp.fractionMax, static_cast<double>(fg.fraction));
    ++fg.warp.fractions;
    fg.slotPoseValid = false;
    if (warpSettings.head && warpSettings.mode != FramegenMode::Copy) {
        // The slot's predicted eye poses, in the space of the kept frame's (first) projection layer.
        XrSpace space = XR_NULL_HANDLE;
        for (const XrCompositionLayerBaseHeader* l : fg.kept.layers)
            if (l && l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION && space == XR_NULL_HANDLE)
                space = reinterpret_cast<const XrCompositionLayerProjection*>(l)->space;
        if (space != XR_NULL_HANDLE) {
            XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
            li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            li.displayTime = displayTime;
            li.space = space;
            XrViewState vs{XR_TYPE_VIEW_STATE};
            XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
            uint32_t count = 0;
            const XrResult lr = next.LocateViews(session, &li, &vs, 2, &count, views);
            const XrViewStateFlags need = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
            if (XR_SUCCEEDED(lr) && count == 2 && (vs.viewStateFlags & need) == need) {
                fg.slotPose[0] = views[0].pose;
                fg.slotPose[1] = views[1].pose;
                fg.slotPoseValid = true;
            } else if (!fg.headLocateLogged) {
                fg.headLocateLogged = true;
                logf("framegen: the slot's eye poses couldn't be located (%d, %u views, flags 0x%llx): those slots go out "
                     "with frame N's pose, the runtime reprojecting the head",
                     lr, count, static_cast<unsigned long long>(vs.viewStateFlags));
            }
        }
    }
    for (KeptFrame::Source& s : fg.kept.sources)
        s.headed = false;  // warp_draw says which this slot's are
    copy_kept(session);
    // The eyes warped to the slot's pose go out with it (the runtime's own correction then only the prediction's); the
    // others with frame N's own (a slot before may have changed it).
    for (const KeptFrame::Source& s : fg.kept.sources)
        if (s.warp && s.view < 2 && s.layer < fg.kept.layers.size()) {
            auto* proj = const_cast<XrCompositionLayerProjection*>(
                reinterpret_cast<const XrCompositionLayerProjection*>(fg.kept.layers[s.layer]));
            if (s.view >= proj->viewCount)
                continue;
            XrPosef& pose = const_cast<XrCompositionLayerProjectionView*>(proj->views)[s.view].pose;
            if (s.headed) {
                pose = fg.slotPose[s.view];
            } else {
                pose.orientation = {s.orientation[0], s.orientation[1], s.orientation[2], s.orientation[3]};
                pose.position = {s.position[0], s.position[1], s.position[2]};
            }
        }
    // A chain of the layer's own not used for kIdleSlots slots (the eyes warped in place; the menus' left behind):
    // retired, its memory back.
    constexpr int kIdleSlots = 900;
    for (auto it = fg.own.begin(); it != fg.own.end();) {
        if (it->chain && ++it->idleSlots > kIdleSlots && !it->pending.acquired) {
            logf("framegen: swapchain %p %ux%u unused for %d slots: let go of", static_cast<void*>(it->chain), it->width,
                 it->height, kIdleSlots);
            fg.retired.push_back({it->chain, 8});
            it = fg.own.erase(it);
        } else {
            ++it;
        }
    }
    XrFrameEndInfo info = fg.kept.info;
    info.displayTime = displayTime;
    const XrResult r = next.EndFrame(session, &info);
    // Retired chains go once the runtime is surely done with them.
    for (auto it = fg.retired.begin(); it != fg.retired.end();) {
        if (--it->frames <= 0) {
            next.DestroySwapchain(it->chain);
            it = fg.retired.erase(it);
        } else {
            ++it;
        }
    }
    fg.current.atMs = static_cast<int64_t>(static_cast<double>(qpc_now()) * cpu.msPerTick);
    fg.current.slotGpuMs = fg.gpu.lastMs;
    if (const int64_t lead = fg.pacer.lead(); lead > 0)  // the wake-up: display time less the runtime's usual lead
        fg.current.afterWakeMs = static_cast<double>(lead - (displayTime - fg_qpc_ns())) / 1e6;
    fg.current.realAfterWakeMs = fg.realAfterWakeMs;
    ring_add(fg.current);
    if (XR_SUCCEEDED(r)) {
        fg.osdGenerated.fetch_add(1, std::memory_order_relaxed);
        const int64_t slotPeriod = displayTime - fg.realTime;  // a slot one period past its real frame (2x)
        if (!fg.cover && fg.realTime > 0 && slotPeriod > 2'000'000 && slotPeriod < 50'000'000)  // (a cover's is two)
            fg.osdPeriodNs.store(slotPeriod, std::memory_order_relaxed);
        if (fg.gpu.lastMs > 0) {
            const double was = fg.osdSlotGpuMs.load(std::memory_order_relaxed);
            fg.osdSlotGpuMs.store(was < 0 ? fg.gpu.lastMs : 0.9 * was + 0.1 * fg.gpu.lastMs, std::memory_order_relaxed);
        }
    }
    if (XR_FAILED(r))
        logf("framegen: the runtime refused the generated frame (%d)", r);
    else if (!fg.loggedFirst) {
        fg.loggedFirst = true;
        logf("framegen: first generated frame (%u layers, %zu projection views copied into the layer's own chains)",
             info.layerCount, fg.kept.sources.size());
    }
    return r;
}

void log_stats() {
    const FramegenPacer::Stats s = fg.pacer.take_stats();
    const uint64_t slots = s.generated + s.failed;
    const auto ms = [](int64_t ns, uint64_t n) { return n ? static_cast<double>(ns) / 1e6 / static_cast<double>(n) : 0.0; };
    const auto msMax = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
    const double gpuMs = fg.gpu.count ? fg.gpu.sumMs / static_cast<double>(fg.gpu.count) : 0.0;
    logf("framegen: real %llu, generated %llu (%llu after an early wait), missed %llu, pass-through %llu, failed %llu, "
         "joined %llu, not kept %llu; the game's frame interval %.2f ms (longest %.2f); slot between: the game held for "
         "its wait %.2f ms, begun %.2f ms after it returned (longest %.2f), xrBeginFrame %.2f ms (longest %.2f), copy and "
         "xrEndFrame %.2f ms (longest %.2f), then the game's wait %.2f ms; copy CPU %.3f ms, GPU %.3f ms (%llu views "
         "copied, %llu shown from their own chain); missed slots held to their wake-up %llu (%.2f ms, longest %.2f); a "
         "real frame's GPU %.2f ms",
         static_cast<unsigned long long>(s.real), static_cast<unsigned long long>(s.generated),
         static_cast<unsigned long long>(s.early), static_cast<unsigned long long>(s.missed),
         static_cast<unsigned long long>(s.passThrough), static_cast<unsigned long long>(s.failed),
         static_cast<unsigned long long>(s.joined), static_cast<unsigned long long>(s.unkept),
         ms(s.intervalNs, s.intervals), msMax(s.intervalMaxNs), ms(s.firstWaitNs, slots), ms(s.lateNs, slots),
         msMax(s.lateMaxNs), ms(s.beginNs, slots), msMax(s.beginMaxNs), ms(s.endNs, slots), msMax(s.endMaxNs),
         ms(s.secondWaitNs, slots), ms(fg.copyNs, fg.copySlots), gpuMs, static_cast<unsigned long long>(fg.copied),
         static_cast<unsigned long long>(fg.copyFallbacks), static_cast<unsigned long long>(s.throttled),
         ms(s.throttledNs, s.throttled), msMax(s.throttledMaxNs),
         fg.frameGpu.count ? fg.frameGpu.sumMs / static_cast<double>(fg.frameGpu.count) : 0.0);
    fg.frameGpu.sumMs = 0;
    fg.frameGpu.count = 0;
    // The slot's GPU cost by part (the D3D12 backend: ACE), averaged over the slots read back this window; at 2x one slot
    // per real frame, so also the frame generation's own GPU per real frame (ACE's input copies on the game's own list:
    // the mod's 'ace framegen cost' line).
    if (cost.slots) {
        const double n = static_cast<double>(cost.slots);
        std::string parts;
        double sum = 0;
        for (int p = 0; p < kCostParts; ++p) {
            sum += cost.sumMs[p];
            char one[200];
            std::snprintf(one, sizeof(one), "%s%s %.3f ms", p ? "; " : "", kCostPartNames[p], cost.sumMs[p] / n);
            parts += one;
            cost.sumMs[p] = 0;
        }
        logf("framegen cost: GPU per slot (%llu slots read): %s; the parts' sum %.3f ms, first mark to last %.3f ms (the "
             "slot timer above: %.3f); trims %s: counters every %uth pixel (framegen_trim_counts %d), one flush a slot "
             "(framegen_trim_flush %d), the context cleared not guarded (framegen_trim_guard %d)%s",
             static_cast<unsigned long long>(cost.slots), parts.c_str(), sum / n, cost.totalMs / n, gpuMs,
             sweepTrimsOff.load() ? "OFF for the sweep's step" : "as the ini has them", fg.warp.countEvery,
             warpSettings.trimCounts ? 1 : 0, warpSettings.trimFlush ? 1 : 0, warpSettings.trimGuard ? 1 : 0,
             fg.copySlots ? (", CPU in the slot's copy and warp " + std::to_string(ms(fg.copyNs, fg.copySlots)) + " ms").c_str()
                          : "");
        cost.totalMs = 0;
        cost.slots = 0;
    }
    if (fg.stalls)  // stalled real frames (over kStallPeriods refreshes), their own lines the first kStallsLogged a window
        logf("framegen: stalls: %llu real frames over %lld refreshes in this window (longest %.1f ms), %d of them in "
             "detail (the 'framegen: stall' lines, up to %d a window); %llu this session, %d in detail",
             static_cast<unsigned long long>(fg.stalls), static_cast<long long>(kStallPeriods), fg.stallMaxMs,
             fg.stallsWindowLogged, kStallsLogged, static_cast<unsigned long long>(fg.stallsSession), fg.stallsLogged);
    fg.stalls = 0;
    fg.stallsWindowLogged = 0;
    fg.stallWindowNs = fg_qpc_ns();
    fg.stallMaxMs = 0;
    WarpPass& w = fg.warp;
    if (fg.sweep.on && w.warped && !fg.sweep.armed.exchange(true))
        logf("framegen sweep: frame generation running (%llu eyes warped this window): the sweep starts at the next frame",
             static_cast<unsigned long long>(w.warped));
    if (w.warped || w.unwarped) {
        const double sampled = static_cast<double>(w.sampled ? w.sampled : 1);
        logf("framegen: extrapolation: %llu eyes warped (%llu in the output chain itself, %llu with the focus view's own "
             "vectors in its box), %llu copied (no vectors of their frame); of the pixels counted (every %uth) %.1f%% moved, %.1f%% suppressed (the unwarped pixel), %.1f%% at an edge "
             "(two surfaces, each moved with its own push; in the focus box %.1f%% of its %llu counted pixels, outside it %.1f%%), %.1f%% held by the colour check (%llu eyes checked against the "
             "real frame before), %.1f%% the game's UI kept (%llu eyes with its mask); copy and warp GPU %.3f ms a slot",
             static_cast<unsigned long long>(w.warped), static_cast<unsigned long long>(w.inPlace),
             static_cast<unsigned long long>(w.focusWarped), static_cast<unsigned long long>(w.unwarped), w.countEvery,
             100.0 * static_cast<double>(w.moved) / sampled, 100.0 * static_cast<double>(w.suppressed) / sampled,
             100.0 * static_cast<double>(w.edges) / sampled,
             w.focusSampled ? 100.0 * static_cast<double>(w.focusEdges) / static_cast<double>(w.focusSampled) : 0.0,
             static_cast<unsigned long long>(w.focusSampled),
             w.sampled > w.focusSampled ? 100.0 * static_cast<double>(w.edges - std::min(w.edges, w.focusEdges)) /
                                              static_cast<double>(w.sampled - w.focusSampled)
                                        : 0.0,
             100.0 * static_cast<double>(w.held) / sampled,
             static_cast<unsigned long long>(w.checked), 100.0 * static_cast<double>(w.uiHeld) / sampled,
             static_cast<unsigned long long>(w.uiMasked), gpuMs);
        // The reactive mask's hold (a game that gives one: ACE's DLSS bias mask), its own line; once seen, every window.
        if (w.reactiveEyes || w.reactiveSeen) {
            w.reactiveSeen = true;
            const uint64_t outside = w.sampled > w.focusSampled ? w.sampled - w.focusSampled : 0;
            logf("framegen: reactive: %.2f%% of the counted pixels held as reactive (particles, smoke, spray: frame N's own "
                 "pixel %s; in the focus box %.2f%% of its counted pixels, outside it %.2f%%); %llu "
                 "of %llu eyes warped with a mask (%llu with the focus view's own, else the eye's read in the box)%s",
                 100.0 * static_cast<double>(w.reactiveHeld) / sampled, reactive_mode_text().c_str(),
                 w.focusSampled ? 100.0 * static_cast<double>(w.focusReactiveHeld) / static_cast<double>(w.focusSampled) : 0.0,
                 outside ? 100.0 * static_cast<double>(w.reactiveHeld - std::min(w.reactiveHeld, w.focusReactiveHeld)) /
                               static_cast<double>(outside)
                         : 0.0,
                 static_cast<unsigned long long>(w.reactiveEyes), static_cast<unsigned long long>(w.warped),
                 static_cast<unsigned long long>(w.focusReactiveEyes),
                 warpSettings.debug ? "; debug: yellow = held as reactive" : "");
            // The mask's bytes over the counted pixels with a mask, outside the focus box and in it (the commonest 8):
            // which flags the game sets where (framegen_debug_reactive shows them in colour). framegen_diag only.
            for (int b = 0; b < 2 && warpSettings.diag; ++b) {
                uint64_t nonzero = 0;
                for (int v = 1; v < 256; ++v)
                    nonzero += w.maskHist[b][v];
                w.maskHist[b][0] = w.maskCounted[b] > nonzero ? w.maskCounted[b] - nonzero : 0;
            }
            if (warpSettings.diag)
                logf("framegen: reactive mask bytes over the counted pixels: outside the focus box (%llu): %s; in the focus box "
                 "(%llu): %s",
                 static_cast<unsigned long long>(w.maskCounted[0]), warp_mask_top_bytes(w.maskHist[0], w.maskCounted[0], 8).c_str(),
                 static_cast<unsigned long long>(w.maskCounted[1]), warp_mask_top_bytes(w.maskHist[1], w.maskCounted[1], 8).c_str());
        }
        // The glass mask (the scene before and after its translucent layers), its own line; once seen, every window
        // (framegen_diag only).
        if (warpSettings.diag && (w.glassEyes || w.glassSeen)) {
            w.glassSeen = true;
            const auto share = [](uint64_t part, uint64_t whole) {
                return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
            };
            const uint64_t* g = w.glass;
            logf("framegen: glass mask: held %.2f%% of the counted pixels with it in the focus box (%llu), %.2f%% outside "
                 "it (%llu); any glass (value over 0.02) %.2f%% in the box, %.2f%% outside; its mean value %.3f in the box, "
                 "%.3f outside (threshold %.2f); framegen_glass_mode %d (%s); %llu of %llu eyes warped with its inputs "
                 "(%llu with the focus view's own, else the eye's read in the box)%s",
                 share(g[kWarpGlassHeld + 1], g[kWarpGlassCounted + 1]), static_cast<unsigned long long>(g[kWarpGlassCounted + 1]),
                 share(g[kWarpGlassHeld], g[kWarpGlassCounted]), static_cast<unsigned long long>(g[kWarpGlassCounted]),
                 share(g[kWarpGlassAny + 1], g[kWarpGlassCounted + 1]), share(g[kWarpGlassAny], g[kWarpGlassCounted]),
                 g[kWarpGlassCounted + 1] ? static_cast<double>(g[kWarpGlassValueSum + 1]) / 255.0 /
                                                static_cast<double>(g[kWarpGlassCounted + 1])
                                          : 0.0,
                 g[kWarpGlassCounted] ? static_cast<double>(g[kWarpGlassValueSum]) / 255.0 / static_cast<double>(g[kWarpGlassCounted])
                                      : 0.0,
                 warpSettings.glassThreshold, warpSettings.glassMode, glass_mode_text(warpSettings.glassMode),
                 static_cast<unsigned long long>(w.glassEyes), static_cast<unsigned long long>(w.warped),
                 static_cast<unsigned long long>(w.focusGlassEyes),
                 warpSettings.debugReactive ? "; framegen_debug_reactive: cyan = glass (strong where held)" : "");
        }
        // The masks' read-back again in the next window (its line each window).
        for (WarpPass::ReactiveProbe& p : w.reactiveProbe)
            if (!p.pending)
                p.done = false;
        // The head removal check again in the next window; a view with the head still all window said so.
        {
            std::string still;
            for (int v = 0; v < 4; ++v) {
                WarpPass::HeadProbe& p = w.headProbe[v];
                if (!p.done && !p.pending && p.still) {
                    still += (still.empty() ? "" : ", ") + std::to_string(v);
                    p.still = 0;
                }
                if (!p.pending)
                    p.done = false;
            }
            if (!still.empty() && warpSettings.diag)
                logf("framegen: head removal check: views %s not checked this window (the head under 0.2 deg and 2 mm "
                     "between every two real frames)",
                     still.c_str());
        }
        if (fg.coverSlots || fg.coverThenOnTime || fg.coverThenLate)
            logf("framegen: late-frame covers: %llu (a real frame a refresh late, its next slot generated from it too), "
                 "pushed %.2f of a game frame on average; the real frame after them in its slot %llu, later %llu",
                 static_cast<unsigned long long>(fg.coverSlots),
                 fg.coverSlots ? fg.coverFractionSum / static_cast<double>(fg.coverSlots) : 0.0,
                 static_cast<unsigned long long>(fg.coverThenOnTime), static_cast<unsigned long long>(fg.coverThenLate));
        fg.coverSlots = fg.coverThenOnTime = fg.coverThenLate = 0;
        fg.coverFractionSum = 0;
        if (w.headTakenOut || w.headLeftIn)
            logf("framegen: the head's own motion taken out of the game's vectors in %llu views (%llu more carried it, "
                 "the frame before's pose not kept: pushed with it in)",
                 static_cast<unsigned long long>(w.headTakenOut), static_cast<unsigned long long>(w.headLeftIn));
        if (fg.headSlots)
            logf("framegen: the head's motion to the slot drawn by the warp: %.2f deg of turn on average (%.2f at most), "
                 "%.1f mm of move, %llu eyes; the slot's predicted pose submitted",
                 fg.headTurnSum / static_cast<double>(fg.headSlots), fg.headTurnMax,
                 fg.headMoveSum / static_cast<double>(fg.headSlots), static_cast<unsigned long long>(fg.headSlots));
        fg.headTurnSum = fg.headMoveSum = fg.headTurnMax = 0;
        fg.headSlots = 0;
        if (w.fractions)
            logf("framegen: the push's fraction of the vectors: %.3f on average (%.3f-%.3f; 0.5 at half rate, less after a "
                 "long frame)",
                 w.fractionSum / static_cast<double>(w.fractions), w.fractionMin, w.fractionMax);
        // Every pixel still over a whole window of slots: standing still (the pits, a pause), or no vectors made (the
        // framegen3 run: the eyes' slots made again every pass, their vectors zero).
        if (w.warped && w.sampled && !w.moved)
            log_line("framegen: the vectors are zero: no pixel moved over these slots (standing still, or the eyes' "
                     "vectors aren't made: 'lmu dlss: vectors only' lines say how many slots were made)");
    }
    w.warped = w.unwarped = w.sampled = w.suppressed = w.moved = w.edges = w.held = w.checked = w.uiMasked = w.uiHeld = w.inPlace = w.focusWarped = 0;
    w.focusEdges = w.focusSampled = 0;
    w.reactiveEyes = w.focusReactiveEyes = w.reactiveHeld = w.focusReactiveHeld = 0;
    w.maskCounted[0] = w.maskCounted[1] = 0;
    std::memset(w.maskHist, 0, sizeof(w.maskHist));
    std::memset(w.glass, 0, sizeof(w.glass));
    w.glassEyes = w.focusGlassEyes = 0;
    w.headTakenOut = w.headLeftIn = 0;
    w.fractionSum = 0, w.fractionMin = 1, w.fractionMax = 0;
    w.fractions = 0;
    fg.copyNs = 0;
    fg.copySlots = 0;
    fg.copied = fg.copyFallbacks = 0;
    fg.gpu.sumMs = 0;
    fg.gpu.count = 0;
    if (copyBeforeRelease.load(std::memory_order_relaxed)) {
        uint64_t copies = 0, failed = 0, bytes = 0;
        v4d3d11_framegen_copies(copies, failed, bytes);
        logf(
            "framegen: copy before release: %llu copies of our images before their release this window (%llu failed), "
            "%.1f MB held; the slot between reads them",
            static_cast<unsigned long long>(copies), static_cast<unsigned long long>(failed),
            static_cast<double>(bytes) / (1024.0 * 1024.0));
    }
    framegen_d3d12_log_stats();
    if (s.splitSlots || s.splitHeld || s.splitNoSlot || s.splitUnowed)
        logf("framegen: split threads (the game waits on thread %lu, ends on %lu): %llu slots between made on the ending "
             "thread (%llu generated, %llu refused by the runtime, %llu whose state went to the game's next wait: missed or "
             "pass-through); the ending thread's time in a slot %.2f ms (longest %.2f): the runtime's wait %.2f ms "
             "(longest %.2f), begun %.2f ms after it returned (longest %.2f), xrBeginFrame %.2f ms (longest %.2f), warp and "
             "xrEndFrame %.2f ms (longest %.2f); the game's xrWaitFrame held for its slot %llu times, %.2f ms on average "
             "(longest %.2f), let go after %lld ms with no xrEndFrame %llu; frames ended with a slot owed but none made "
             "(not kept, disarmed) %llu; kept frames ended with no slot owed (out of order) %llu",
             static_cast<unsigned long>(fg.waitThread.load()), static_cast<unsigned long>(fg.endThread.load()),
             static_cast<unsigned long long>(s.splitSlots), static_cast<unsigned long long>(s.generated),
             static_cast<unsigned long long>(s.failed), static_cast<unsigned long long>(s.splitHandoffs),
             ms(s.splitSlotNs, s.splitSlots), msMax(s.splitSlotMaxNs), ms(s.firstWaitNs, slots), msMax(s.firstWaitMaxNs),
             ms(s.lateNs, slots), msMax(s.lateMaxNs), ms(s.beginNs, slots), msMax(s.beginMaxNs), ms(s.endNs, slots),
             msMax(s.endMaxNs), static_cast<unsigned long long>(s.splitHeld), ms(s.splitHeldNs, s.splitHeld),
             msMax(s.splitHeldMaxNs), static_cast<long long>(kSplitHoldLimitMs),
             static_cast<unsigned long long>(s.splitLetGo), static_cast<unsigned long long>(s.splitNoSlot),
             static_cast<unsigned long long>(s.splitUnowed));
}

// Holds the calling thread until fg_qpc_ns() reads `untilNs`: a high-resolution timer for all but the last
// millisecond, then a spin.
void sleep_until(int64_t untilNs) {
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;) {
        const int64_t left = untilNs - fg_qpc_ns();
        if (left <= 0)
            return;
        if (left > 1'500'000 && timer) {
            LARGE_INTEGER due;
            due.QuadPart = -(left - 1'000'000) / 100;  // relative, 100 ns units
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(timer, 50);
            continue;
        }
        YieldProcessor();
    }
}

FramegenPacer::Runtime runtime_for(XrSession session) {
    FramegenPacer::Runtime rt;
    rt.wait = [session](XrFrameState& s) {
        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        return next.WaitFrame(session, &waitInfo, &s);
    };
    rt.begin = [session] {
        XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
        return next.BeginFrame(session, &beginInfo);
    };
    rt.endGenerated = [session](XrTime displayTime) { return end_generated(session, displayTime); };
    rt.startWait = [session] { fg.early.start(session); };
    rt.joinWait = [](XrFrameState& s, int64_t& returnedNs) { return fg.early.join(s, returnedNs); };
    rt.sleepUntil = sleep_until;
    return rt;
}

// The real frame's GPU time: from the game's xrBeginFrame (begin) to past its xrEndFrame (end). On the game's thread.
void frame_gpu_mark(bool begin) {
    ID3D11Device* device = session_device();
    if (!device)
        return;
    const Fg12Own own(kFg12OwnGpuMark);  // (D3D11On12: the multi-view service passes its D3D12 work through)
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    GpuTiming& g = fg.frameGpu;
    if (begin) {
        if (g.open < 0)
            g.open = gpu_timing_start(g, device, context.Get());
    } else if (g.open >= 0) {
        gpu_timing_end(g, context.Get(), g.open);
        g.open = -1;
    }
    framegen_d3d12_flush();  // D3D12: the timestamp onto the game's queue now, where it marks the frame
}

constexpr int kMissesLogged = 20;

void log_miss(const FramegenPacer::Waited& w) {
    // A gap of many periods is a load or a pause, not a missed slot on track: not one of the lines kept for those
    // (all twenty went to the session's load).
    if (fg.missesLogged >= kMissesLogged || w.periodsAhead > 4.5)
        return;
    ++fg.missesLogged;
    const auto ms = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
    char wake[96];
    if (w.wakeKnown)
        std::snprintf(wake, sizeof(wake), "%.2f ms %s its wake-up", ms(w.returnedBeforeWakeNs < 0 ? -w.returnedBeforeWakeNs
                                                                                               : w.returnedBeforeWakeNs),
                      w.returnedBeforeWakeNs < 0 ? "after" : "before");
    else
        std::snprintf(wake, sizeof(wake), "its wake-up not known yet");
    logf("framegen: missed slot %d of %d logged: the runtime's state %.2f periods past the kept frame's; its wait %s "
         "(started %.2f ms after the game's last wait returned, held %.2f ms) came back %s; the game held %.2f ms to "
         "it; the last real frame's GPU %.2f ms",
         fg.missesLogged, kMissesLogged, w.periodsAhead, w.early ? "early, on the worker" : "inline",
         ms(w.startAfterGameNs), ms(w.blockedNs), wake, ms(w.throttledNs), fg.frameGpu.lastMs);
}

// Which threads the game waits and ends its frames on, once both are known (on two threads the slots are made on the
// ending one: framegen_threads).
void log_threads_once(DWORD endThread, bool other) {
    if (fg.threadsLogged || !endThread)
        return;
    fg.threadsLogged = true;
    logf("framegen: the game's xrWaitFrame on thread %lu, its xrEndFrame on thread %lu (%s)", GetCurrentThreadId(), endThread,
         other ? "another thread: split threads (slots made on the ending thread)" : "the same thread");
}

// Every kept frame forgotten. Under fg.mutex.
void forget_kept() {
    fg.pacer.drop();
    fg.kept = KeptFrame{};
    fg.candidate = KeptFrame{};
    fg.candidateReady = false;
}

}  // namespace

bool framegen_keep(const XrFrameEndInfo* submitted) {
    if (!experiment.framegen)
        return false;
    std::lock_guard guard(fg.mutex);
    fg.candidateReady = deep_copy(submitted, fg.candidate);
    if (fg.candidateReady) {
        framegen_d3d12_mark_kept();
        // Picture Perfect (Interpolate): copy real frame N into the 2-slot native D3D12 history ring and, when armed
        // with N-1 in history, render midpoint N-0.5 into the next output image so next.EndFrame presents N-0.5 while
        // real N is held for the intermediate slot.
        if (warpSettings.mode == FramegenMode::Interpolate && submitted) {
            if (framegen_d3d12_native_active()) {
                if (!fg.armed) {
                    framegen_d3d12_native_interp_reset();
                } else {
                    std::vector<KeptFrame::Source*> inPlace;
                    XrSwapchain outChain = XR_NULL_HANDLE;
                    std::vector<NativeD3D12WarpEye> eyes;
                    if (build_native_d3d12_eyes(fg.candidate, submitted->displayTime, fg.realTime, 0.5f, true, inPlace,
                                                outChain, eyes)) {
                        std::vector<uint32_t> counts(kWarpCountsTotal, 0);
                        bool countsReady = false;
                        uint64_t countsSeqOut = 0;
                        double slotGpuMs = -1.0;
                        int outIndex = -1, frameIndex = -1;
                        if (framegen_d3d12_native_interp_present(outChain, eyes.data(), eyes.size(), true, counts.data(),
                                                                 fg.ringCount, countsReady, countsSeqOut, slotGpuMs,
                                                                 outIndex, frameIndex)) {
                            fg.candidate.interpHeld = true;
                            WarpPass& w = fg.warp;
                            w.warped += inPlace.size();
                            w.inPlace += inPlace.size();
                            for (const NativeD3D12WarpEye& ne : eyes) {
                                if (ne.focus)
                                    ++w.focusWarped;
                                if (ne.reactive || ne.focusReactive) {
                                    ++w.reactiveEyes;
                                    w.focusReactiveEyes += ne.focusReactive ? 1 : 0;
                                }
                                if ((ne.glassOpaque && ne.glassComposed) || (ne.focusGlassOpaque && ne.focusGlassComposed)) {
                                    ++w.glassEyes;
                                    w.focusGlassEyes += (ne.focusGlassOpaque && ne.focusGlassComposed) ? 1 : 0;
                                }
                            }
                            if (countsReady) {
                                w.sampled += counts[0];
                                w.suppressed += counts[1];
                                w.moved += counts[2];
                                w.edges += counts[3];
                            }
                            if (slotGpuMs >= 0.0) {
                                fg.gpu.lastMs = slotGpuMs;
                                fg.gpu.sumMs += slotGpuMs;
                                ++fg.gpu.count;
                            }
                        }
                    }
                }
            } else if (!framegen_d3d12_active()) {
                if (!fg.armed) {
                    d3d11_interp_reset();
                } else if (d3d11_interp_present(fg.candidate, submitted->displayTime)) {
                    fg.candidate.interpHeld = true;
                }
            }
        }
    }
    return fg.candidateReady;
}

namespace {

// A slot between as a stall's line tells it: what it was and what its parts took on the ending thread.
std::string stall_slot_text(FramegenPacer::Kind kind, int64_t lateNs, int64_t beginNs, int64_t endNs, double periodsAhead) {
    const auto ms = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
    char t[240];
    const double period = fg.runtimePeriodNs > 0 ? static_cast<double>(fg.runtimePeriodNs) / 1e6 : 0.0;
    switch (kind) {
    case FramegenPacer::Kind::Generated:
        std::snprintf(t, sizeof(t),
                      "generated, begun %.2f ms after its wait returned (%s), xrBeginFrame %.2f ms, our warp and xrEndFrame "
                      "%.2f ms (the D3D11On12 flush in it)",
                      ms(lateNs), period > 0 && ms(lateNs) > period ? "LATE: over a refresh" : "in time", ms(beginNs),
                      ms(endNs));
        break;
    case FramegenPacer::Kind::Missed:
        std::snprintf(t, sizeof(t), "missed (its state %.2f periods past frame N's: the frame came too late for it)",
                      periodsAhead);
        break;
    case FramegenPacer::Kind::Joined: std::snprintf(t, sizeof(t), "none to make (not kept or disarmed)"); break;
    default: std::snprintf(t, sizeof(t), "passed through (shouldRender false, or a runtime call failed)"); break;
    }
    return t;
}

// Automatic 2x's two thresholds as its lines give them: the kick-in (2x below N% of the refresh, in fps) and the return
// (the full rate's predicted share over belowShare x (1 + headroom), put as the need p90 it takes: a refresh / that).
std::string auto_thresholds_text(double periodMs) {
    const FramegenAutomatic& a = fg.automatic;
    char fps[32] = "", need[48] = "";  // with the refresh known
    if (periodMs > 0) {
        std::snprintf(fps, sizeof(fps), " (%.0f fps)", warpSettings.autoBelowPercent * 10.0 / periodMs);
        std::snprintf(need, sizeof(need), ": the need p90 under %.2f ms", periodMs / a.return_share());
    }
    char text[256];
    std::snprintf(text, sizeof(text), "2x below %d%%%s; the full rate again at a predicted %.0f%% (%d%% x %.2f%s)",
                  warpSettings.autoBelowPercent, fps, 100.0 * a.return_share(), warpSettings.autoBelowPercent,
                  1.0 + a.headroomShare, need);
    return text;
}

// Automatic 2x's settings in effect (the ini's, the menu's or the sweep's), under fg.mutex: a change starts the backoff
// over (FramegenAutomatic::settings_changed), so the new setting is tried after the hold.
void set_automatic(bool automatic, int belowPercent, int headroomPercent) {
    warpSettings.automatic = automatic;
    warpSettings.autoBelowPercent = belowPercent;
    warpSettings.autoHeadroomPercent = headroomPercent;
    fg.automatic.belowShare = belowPercent / 100.0;
    fg.automatic.headroomShare = headroomPercent / 100.0;
    fg.automatic.settings_changed();
}

// One stalled real frame's line (kStallsLogged a window; then counted for the stats line): where its time went, ours
// against the game's, and the slot between made for it.
void log_stall(const StallSample& s, bool slotTried, bool slotRan, const FramegenPacer::Waited& w) {
    ++fg.stalls;
    ++fg.stallsSession;
    fg.stallMaxMs = std::max(fg.stallMaxMs, s.intervalMs);
    // A window by time too: the stats line runs only while frame generation is armed (Automatic at the full rate isn't).
    if (const int64_t now = fg_qpc_ns(); now - fg.stallWindowNs >= kStallWindowNs) {
        fg.stallWindowNs = now;
        fg.stallsWindowLogged = 0;
    }
    if (fg.stallsWindowLogged >= kStallsLogged)
        return;
    ++fg.stallsWindowLogged;
    ++fg.stallsLogged;
    const std::string before =
        s.before.known ? stall_slot_text(s.before.kind, s.before.lateNs, s.before.beginNs, s.before.endNs, s.before.periodsAhead)
                       : std::string("none made on the ending thread yet");
    const std::string after = slotRan ? stall_slot_text(w.kind, w.lateNs, w.beginNs, w.endNs, w.periodsAhead)
                              : slotTried ? std::string("not made (the runtime's state handed on)")
                              : fg.split  ? std::string("none owed")
                                          : std::string("made at the game's next xrWaitFrame (one thread: not timed here)");
    char vram[160] = "VRAM not sampled yet";
    if (s.vram)
        std::snprintf(vram, sizeof(vram), "VRAM %.0f MB used of a %.0f MB budget (%.0f%%), %.0f MB in system memory (the "
                                          "watch's sample %.0f ms before)",
                      s.vramUsed, s.vramBudget, s.vramBudget > 0 ? 100.0 * s.vramUsed / s.vramBudget : 0.0, s.vramSystem,
                      s.vramAgoMs);
    logf("framegen: stall %d of %d in this window logged (%d this session): the game's frame N-1 -> N %.1f ms (%.1f refreshes) by its xrEndFrames, %.1f "
         "by its frame starts, %.1f by display; its CPU outside xrWaitFrame %.1f ms (held in xrWaitFrame %.2f ms); the "
         "last real frame's GPU %.2f ms, our last slot's copies and warp %.2f ms GPU (both as last read back: a few "
         "frames old; ACE's vector copies run on its own list, inside its GPU time); %s; the slot between before it: %s; "
         "the slot between for it: %s; ours in it: %s",
         fg.stallsWindowLogged, kStallsLogged, fg.stallsLogged, s.intervalMs, s.periods, s.byStartsMs, s.byDisplayMs, s.cpuMs, s.waitMs,
         s.frameGpuMs, s.slotGpuMs, vram, before.c_str(), after.c_str(),
         s.dump && s.ini ? "a capture dump (Ctrl+Alt+F) AND an ini re-read applied"
         : s.dump        ? "a capture dump (Ctrl+Alt+F: our own stall)"
         : s.ini         ? "an ini re-read applied (live settings)"
                         : "no capture dump, no ini re-read");
    if (fg.stallsWindowLogged == kStallsLogged)
        logf("framegen: stalls: %d logged in detail in this window; the rest of it only counted (the stats line)",
             kStallsLogged);
}

}  // namespace

void framegen_real_ended(XrResult result, XrTime displayTime, bool kept) {
    if (!experiment.framegen)
        return;
    std::lock_guard guard(fg.mutex);
    fg.endThread = GetCurrentThreadId();
    kept = kept && fg.candidateReady && XR_SUCCEEDED(result);
    if (kept) {
        std::swap(fg.kept, fg.candidate);
        fg.candidate = KeptFrame{};
    }
    fg.candidateReady = false;
    frame_gpu_mark(false);
    if (XR_SUCCEEDED(result))
        fg.osdReal.fetch_add(1, std::memory_order_relaxed);
    StallSample stall;
    {  // Automatic 2x: this real frame's interval, work and GPU time
        const int64_t now = fg_qpc_ns();
        if (warpSettings.automatic && XR_SUCCEEDED(result) && fg.lastRealEndNs > 0) {
            // The game's needs: CPU by its threads (framegen.h framegen_cpu_need: one thread, its interval less the time
            // it was held in xrWaitFrame, at 2x the pacing's holds; split threads, the larger of the waiting thread's work
            // outside xrWaitFrame and the ending thread's xrBeginFrame to xrEndFrame); GPU, the GPU's busy share of the
            // interval (every process: a full GPU is full whoever fills it) less frame generation's own slot (it goes
            // away at the full rate). framegen18 took the GPU from the real frame's xrBeginFrame to its xrEndFrame and
            // the CPU from the wait's return: 2-3 ms, far under the game's 11-22 ms.
            const int64_t interval = now - fg.lastRealEndNs;
            const DWORD self = GetCurrentThreadId();
            const DWORD waiter = fg.waitThread.load();
            const bool split = waiter && waiter != self;  // the game waits on another thread than this ending one
            // The ending thread's own frame: from its xrBeginFrame (on this thread, after the last real frame ended).
            const int64_t renderWork = fg.beginThread.load() == self && fg.beginNs > fg.lastRealEndNs ? now - fg.beginNs : 0;
            const int64_t waitWork = fg.waitWorkNs.load(std::memory_order_relaxed);
            const int64_t cpuNeed = framegen_cpu_need(split, interval, fg.gameWaitHoldNs.load(std::memory_order_relaxed),
                                                      waitWork, renderWork);
            fg.autoWaitWorkMs = static_cast<double>(waitWork) / 1e6;
            fg.autoRenderWorkMs = static_cast<double>(renderWork) / 1e6;
            fg.autoCpuMs = static_cast<double>(cpuNeed) / 1e6;
            if (split && !fg.autoSplitLogged) {
                fg.autoSplitLogged = true;
                logf("framegen automatic: split threads (waits on %lu, begins %s, ends on %lu): the game's CPU need the "
                     "larger of the waiting thread's work outside xrWaitFrame (%.2f ms now) and the ending thread's "
                     "xrBeginFrame to xrEndFrame (%.2f ms now%s); the frame interval from the ending thread's xrEndFrames; "
                     "late-frame cover %s on split threads; the game's wait held for its slot at most %lld ms",
                     static_cast<unsigned long>(waiter),
                     fg.beginThread.load() == self ? "there too" : "on another thread", static_cast<unsigned long>(self),
                     fg.autoWaitWorkMs, fg.autoRenderWorkMs,
                     renderWork ? "" : ": not known, the frame begun on another thread or before the last end",
                     fg.pacer.cover ? "on" : "off",
                     static_cast<long long>(kSplitHoldLimitMs));
            }
            int64_t gpu = 0;
            fg.autoGpuBusy = -1;
            if (const GpuLoad load = gpu_load_latest(); load.valid) {
                const double slotMs = fg.armed && fg.gpu.lastMs > 0 ? fg.gpu.lastMs : 0.0;
                gpu = std::max<int64_t>(0, static_cast<int64_t>(load.busy / 100.0 * static_cast<double>(interval) - slotMs * 1e6));
                fg.autoGpuBusy = load.busy;
            }
            const FramegenAutomatic::Switch s = fg.automatic.frame(now, fg.runtimePeriodNs, interval, cpuNeed, gpu);
            if (s.happened) {
                const bool toFull = s.to == FramegenAutomatic::Mode::Full;
                char busy[32] = "not read";
                if (fg.autoGpuBusy >= 0)
                    std::snprintf(busy, sizeof(busy), "%.0f%%", fg.autoGpuBusy);
                char delivered[64] = "";
                if (!toFull)
                    std::snprintf(delivered, sizeof(delivered), "; the delivered rate %.0f%% of the refresh",
                                  100.0 * s.deliveredShare);
                char parts[128] = " (one thread)";
                if (split)
                    std::snprintf(parts, sizeof(parts), " (split threads: waiting thread %.2f, ending thread %.2f%s)",
                                  fg.autoWaitWorkMs, fg.autoRenderWorkMs, renderWork ? "" : " not known");
                char predicted[48] = "not read yet";
                if (s.predictedShare >= 0)
                    std::snprintf(predicted, sizeof(predicted), "%.0f%%", 100.0 * s.predictedShare);
                logf("framegen automatic: %s (why: %s; interval p50 %.2f ms, a refresh %.2f ms; need p90 %.2f ms: CPU %.2f, "
                     "GPU %.2f; GPU busy %s%s; the full rate's predicted share %s; the last frame's CPU %.2f ms%s; %s)",
                     toFull ? "2x -> full rate" : "full rate -> 2x", s.why, s.intervalP50Ms, s.periodMs, s.needP90Ms,
                     s.cpuP90Ms, s.gpuP90Ms, busy, delivered, predicted, fg.autoCpuMs, parts,
                     auto_thresholds_text(s.periodMs).c_str());
            }
        }
        // A stalled real frame: what each part took, read now (its line below, with the slot between made for it).
        if (XR_SUCCEEDED(result) && fg.lastRealEndNs > 0 && fg.runtimePeriodNs > 0 &&
            now - fg.lastRealEndNs > kStallPeriods * fg.runtimePeriodNs) {
            const int64_t interval = now - fg.lastRealEndNs;
            stall.on = true;
            stall.intervalMs = static_cast<double>(interval) / 1e6;
            stall.periods = static_cast<double>(interval) / static_cast<double>(fg.runtimePeriodNs);
            stall.byStartsMs = fg.beginNs > fg.previousBeginNs && fg.previousBeginNs > 0
                                   ? static_cast<double>(fg.beginNs - fg.previousBeginNs) / 1e6
                                   : -1;
            stall.byDisplayMs = displayTime > fg.realTime && fg.realTime > 0 ? static_cast<double>(displayTime - fg.realTime) / 1e6 : -1;
            const int64_t hold = fg.gameWaitHoldNs.load(std::memory_order_relaxed);
            stall.waitMs = static_cast<double>(hold) / 1e6;
            stall.cpuMs = static_cast<double>(std::max<int64_t>(0, interval - hold)) / 1e6;
            stall.frameGpuMs = fg.frameGpu.lastMs;
            stall.slotGpuMs = fg.gpu.lastMs;
            stall.before = fg.lastSlot;
            stall.dump = fg.dumpPressNs > fg.lastRealEndNs;
            stall.ini = iniAppliedNs.load(std::memory_order_relaxed) > fg.lastRealEndNs;
            stall.vram = gpu_watch_vram_latest(stall.vramUsed, stall.vramBudget, stall.vramSystem, stall.vramAgoMs);
        }
        if (XR_SUCCEEDED(result))
            fg.lastRealEndNs = now;
        // Its stats window, every 15 s in either state (the pacer's stats line runs only while armed): the time share in
        // each mode, the switches, and what it reads now.
        if (warpSettings.automatic && now - fg.autoLogNs >= 15'000'000'000) {
            if (fg.autoLogNs > 0) {
                const FramegenAutomatic::Time at = fg.automatic.take_time();
                const double total = at.twoXSeconds + at.fullSeconds;
                char busy[32] = "not read";
                if (fg.autoGpuBusy >= 0)
                    std::snprintf(busy, sizeof(busy), "%.0f%%", fg.autoGpuBusy);
                const double predictedNow = fg.automatic.last_predicted_share();
                char predicted[96] = "not read (at the full rate, or the 2x window not full yet)";
                if (predictedNow >= 0)  // at 2x: the need p90 it went on, against the return's need in the line's end
                    std::snprintf(predicted, sizeof(predicted), "%.0f%% (need p90 %.2f ms)", 100.0 * predictedNow,
                                  fg.automatic.last_need_p90_ms());
                logf("framegen automatic: window %.0f s: %.0f%% at 2x (%.1f s), %.0f%% at the full rate (%.1f s), %d "
                     "switches; now %s; interval p50 %.2f ms (a refresh %.2f ms), the last frame's CPU %.2f ms (waiting "
                     "thread %.2f, ending thread %.2f), GPU busy %s; the full rate's predicted share %s; %s",
                     static_cast<double>(now - fg.autoLogNs) / 1e9, total > 0 ? 100.0 * at.twoXSeconds / total : 0.0,
                     at.twoXSeconds, total > 0 ? 100.0 * at.fullSeconds / total : 0.0, at.fullSeconds, at.switches,
                     fg.automatic.mode() == FramegenAutomatic::Mode::Full ? "the full rate" : "2x",
                     fg.automatic.interval_p50_ms(), static_cast<double>(fg.runtimePeriodNs) / 1e6, fg.autoCpuMs,
                     fg.autoWaitWorkMs, fg.autoRenderWorkMs, busy, predicted,
                     auto_thresholds_text(static_cast<double>(fg.runtimePeriodNs) / 1e6).c_str());
            }
            fg.autoLogNs = now;
        }
    }
    if (const int64_t lead = fg.pacer.lead(); lead > 0 && XR_SUCCEEDED(result))
        fg.realAfterWakeMs = static_cast<double>(lead - (displayTime - fg_qpc_ns())) / 1e6;
    if (XR_SUCCEEDED(result) && fg.coverAt > 0) {  // the real frame after a cover: in the slot right after it, or later
        const int64_t period = fg.osdPeriodNs.load(std::memory_order_relaxed);
        if (period > 0 && displayTime - fg.coverAt <= period + period / 2)
            ++fg.coverThenOnTime;
        else
            ++fg.coverThenLate;
        fg.coverAt = 0;
    }
    if (XR_SUCCEEDED(result) && displayTime > fg.realTime) {  // the vectors' span: this frame's and the one before
        fg.previousRealTime = fg.realTime;
        fg.realTime = displayTime;
    }
    fg.pacer.real_ended(result, displayTime, kept);
    // Split threads (framegen.h): the slot between owed for this frame made here, on the ending thread, then the game's
    // xrWaitFrame held for it let go.
    bool slotRan = false, slotTried = false;
    FramegenPacer::Waited slotWaited;
    if (fg.pacer.owed() || (fg.split && (fg.pacer.kept() || fg.pacer.pending()))) {
        FramegenPacer::Waited w;
        const XrTime realTime = displayTime;
        const bool ran = fg.pacer.split_slot(fg.armed && fg.split, runtime_for(fg.session), w);
        fg.kept = KeptFrame{};  // shown, skipped or not owed: the textures it holds let go
        slotTried = true;
        slotRan = ran;
        slotWaited = w;
        if (ran) {  // kept for a stall's line (the slot before the next real frame)
            fg.lastSlot.known = true;
            fg.lastSlot.kind = w.kind;
            fg.lastSlot.lateNs = w.lateNs;
            fg.lastSlot.beginNs = w.beginNs;
            fg.lastSlot.endNs = w.endNs;
            fg.lastSlot.periodsAhead = w.periodsAhead;
        }
        if (ran && w.kind == FramegenPacer::Kind::Generated)
            fg.splitGeneratedTime = w.generatedTime;
        if (ran && fg.splitSlotsLogged < kSplitSlotsLogged) {
            ++fg.splitSlotsLogged;
            const auto ms = [](int64_t ns) { return static_cast<double>(ns) / 1e6; };
            char what[200];
            if (w.kind == FramegenPacer::Kind::Generated)
                std::snprintf(what, sizeof(what),
                              "generated at display time %lld (%.2f periods past frame N's): xrBeginFrame %.2f ms, warp "
                              "and xrEndFrame %.2f ms (result %d)",
                              static_cast<long long>(w.generatedTime),
                              fg.runtimePeriodNs > 0 ? static_cast<double>(w.generatedTime - realTime) /
                                                           static_cast<double>(fg.runtimePeriodNs)
                                                     : 0.0,
                              ms(w.beginNs), ms(w.endNs), w.generatedResult);
            else if (w.kind == FramegenPacer::Kind::Missed)
                std::snprintf(what, sizeof(what),
                              "missed (its state %.2f periods past frame N's: the frame came too late for the slot "
                              "after it): that state handed to the game's next xrWaitFrame",
                              w.periodsAhead);
            else if (w.kind == FramegenPacer::Kind::Joined)
                std::snprintf(what, sizeof(what),
                              "no slot to make (the frame not kept, or disarmed): the early wait's state handed to the "
                              "game's next xrWaitFrame");
            else
                std::snprintf(what, sizeof(what),
                              "pass-through (shouldRender false, xrBeginFrame failed, or the wait failed: %d): the "
                              "game's next xrWaitFrame gets the state or waits on its own",
                              w.generatedResult);
            logf("framegen: split slot %d of %d logged (made on thread %lu, the ending thread): frame N (display time "
                 "%lld) ended; the runtime's wait for the slot between held %.2f ms (%s); %s",
                 fg.splitSlotsLogged, kSplitSlotsLogged, static_cast<unsigned long>(GetCurrentThreadId()),
                 static_cast<long long>(realTime), ms(w.firstWaitNs), w.early ? "the early one, joined" : "inline", what);
        }
        fg.splitCv.notify_all();
    }
    if (stall.on)
        log_stall(stall, slotTried, slotRan, slotWaited);
}

void framegen_game_waited(int64_t predictedDisplayPeriod, double waitMs) {
    if (!experiment.framegen)
        return;
    const int64_t now = fg_qpc_ns();
    const int64_t hold = static_cast<int64_t>(waitMs * 1e6);
    // The waiting thread's own work since its wait before returned (Automatic on split threads: framegen_cpu_need).
    const int64_t before = fg.gameWaitReturnNs.exchange(now, std::memory_order_relaxed);
    if (before > 0 && now - hold > before)
        fg.waitWorkNs.store(now - hold - before, std::memory_order_relaxed);
    fg.gameWaitHoldNs.store(hold, std::memory_order_relaxed);
    if (predictedDisplayPeriod > 0)
        fg.runtimePeriodNs = predictedDisplayPeriod;
}

void framegen_live_on(bool on) {
    if (!experiment.framegen)
        return;  // off at launch: nothing to turn on live (the next launch)
    if (menuOff.exchange(!on) != !on)
        logf("live: frame generation %s ([experiment] framegen=%d re-read)%s", on ? "on again" : "off", on ? 1 : 0,
             on ? ": armed at the game's next xrWaitFrame" : ": disarmed at the game's next xrWaitFrame, nothing generated "
                                                             "(FramegenBlock::MenuOff); the next launch starts with it off");
}

void framegen_live_automatic(bool automatic, int belowPercent, int headroomPercent) {
    std::lock_guard guard(fg.mutex);
    Framegen::Sweep& sw = fg.sweep;
    const bool edited = sw.iniAutomatic != automatic || sw.iniAutoBelow != belowPercent || sw.iniAutoHeadroom != headroomPercent;
    sw.iniAutomatic = automatic, sw.iniAutoBelow = belowPercent, sw.iniAutoHeadroom = headroomPercent;
    if (sw.on && sw.kind == kWarpSweepAutomatic && sw.step >= 1 && sw.step <= sw.steps) {  // the sweep sets them itself
        if (edited && !sw.iniLogged) {
            sw.iniLogged = true;
            logf("framegen sweep: the ini's framegen_automatic %d / framegen_auto_below_percent %d / "
                 "framegen_auto_headroom_percent %d left while the sweep runs (it sets them itself; they apply when it's "
                 "done; logged once)",
                 automatic ? 1 : 0, belowPercent, headroomPercent);
        }
        return;
    }
    if (warpSettings.automatic == automatic && warpSettings.autoBelowPercent == belowPercent &&
        warpSettings.autoHeadroomPercent == headroomPercent)
        return;
    set_automatic(automatic, belowPercent, headroomPercent);
    logf("live: frame generation %s%s", automatic ? "Automatic" : "Fixed 2x",
         automatic ? (", " + auto_thresholds_text(static_cast<double>(fg.runtimePeriodNs) / 1e6) +
                      " (the backoff starts over)").c_str()
                   : "");
}

float framegen_reactive_threshold_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_reactive_threshold", L"", text, 32, ini);
    return warp_reactive_threshold_of(text);
}

int framegen_reactive_bits_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_reactive_bits", L"", text, 32, ini);
    return warp_reactive_bits_of(text);
}

bool framegen_debug_reactive_ini(const wchar_t* ini) {
    return GetPrivateProfileIntW(L"experiment", L"framegen_debug_reactive", 0, ini) != 0;
}

// framegen_debug_reactive's legend, once a session when it's first on.
void reactive_legend_log() {
    static bool logged = false;
    if (logged || !warpSettings.debugReactive)
        return;
    logged = true;
    std::string legend;
    for (int b = 0; b < 8; ++b)
        legend += (b ? ", bit " : "bit ") + std::to_string(b) + " (0x" + "0123456789abcdef"[(1 << b) >> 4] +
                  "0123456789abcdef"[(1 << b) & 15] + ") " + kWarpReactiveBitNames[b];
    logf("framegen: debug reactive: the generated frames tinted by the reactive mask's flags at each pixel, half over the "
         "image, whatever framegen_reactive_bits holds: %s; several bits: their colours' mean", legend.c_str());
}

const char* soft_blend_text(bool on) {
    return on ? "frame N's own pixel blended in where the gather is unsettled or surfaces come apart"
              : "no blend there: the warped pixel alone (the colour check, UI, reactive flags and glass still hold)";
}

bool framegen_soft_blend_ini(const wchar_t* ini) {
    return GetPrivateProfileIntW(L"experiment", L"framegen_warp_soft_blend", 1, ini) != 0;
}

bool framegen_disocclusion_bg_ini(const wchar_t* ini) {
    return GetPrivateProfileIntW(L"experiment", L"framegen_disocclusion_bg", 1, ini) != 0;
}

// framegen_sweep holds three keys while it runs (head removal, the soft blend, the glass mode): an ini edit to any is left
// (logged once); false otherwise.
bool sweep_holds_ini(int headRemoval, bool softBlend, int glassMode) {
    Framegen::Sweep& s = fg.sweep;
    const bool edited = headRemoval != s.iniHeadRemoval || softBlend != s.iniSoftBlend || glassMode != s.iniGlassMode;
    s.iniHeadRemoval = headRemoval, s.iniSoftBlend = softBlend, s.iniGlassMode = glassMode;
    if (!s.on || s.kind != kWarpSweepGlass || s.step < 1 || s.step > s.steps)
        return false;  // (the trims' A/B leaves these keys to the ini)
    if (edited && !s.iniLogged) {
        s.iniLogged = true;
        logf("framegen sweep: the ini's framegen_head_removal %d / framegen_warp_soft_blend %d / framegen_glass_mode %d "
             "left while the sweep runs (it sets them itself; logged once)",
             headRemoval, softBlend ? 1 : 0, glassMode);
    }
    return true;
}

void framegen_live_soft_blend(bool on) {
    std::lock_guard guard(fg.mutex);
    if (sweep_holds_ini(fg.sweep.iniHeadRemoval, on, fg.sweep.iniGlassMode))
        return;
    if (warpSettings.softBlend != on) {
        logf("live: framegen_warp_soft_blend %d (was %d): %s", on ? 1 : 0, warpSettings.softBlend ? 1 : 0,
             soft_blend_text(on));
        warpSettings.softBlend = on;
    }
}

void framegen_live_disocclusion_bg(bool on) {
    std::lock_guard guard(fg.mutex);
    if (warpSettings.disocclusionBg != on) {
        logf("live: framegen_disocclusion_bg %d (was %d): %s", on ? 1 : 0, warpSettings.disocclusionBg ? 1 : 0,
             on ? "disoccluded pixels keep background read(p)" : "disoccluded pixels blend to read(q)");
        warpSettings.disocclusionBg = on;
    }
}

int framegen_mode_ini(const wchar_t* ini) {
    wchar_t modeText[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_mode", L"extrapolate", modeText, 32, ini);
    return static_cast<int>(warp_mode_of(modeText));
}

void framegen_live_mode(int mode) {
    const FramegenMode nextMode =
        mode == static_cast<int>(FramegenMode::Copy)          ? FramegenMode::Copy
        : mode == static_cast<int>(FramegenMode::Interpolate) ? FramegenMode::Interpolate
                                                              : FramegenMode::Extrapolate;
    std::lock_guard guard(fg.mutex);
    if (warpSettings.mode == nextMode)
        return;
    const FramegenMode was = warpSettings.mode;
    warpSettings.mode = nextMode;
    fg.pacer.cover = warpSettings.cover && warpSettings.mode != FramegenMode::Copy;
    fg.candidate.interpHeld = false;
    fg.kept.interpHeld = false;
    if (framegen_d3d12_native_active())
        framegen_d3d12_native_interp_reset();
    else
        d3d11_interp_reset();
    logf("live: framegen_mode %s (was %s)", warp_mode_name(nextMode), warp_mode_name(was));
}

bool framegen_supports_interpolate() {
    return framegen_d3d12_native_active() || (!framegen_d3d12_active() && session_device() != nullptr);
}

// framegen_sweep's step k's settings applied (no ini write), its line, its headset label. Frame generation off: the
// guards' SweepOff block at the game's next xrWaitFrame (framegen_wait), the same live disarm as Automatic's full rate
// (a slot owed or an early wait pending finishes the split way first); on again: armed at the next xrWaitFrame.
void sweep_apply(int k) {
    Framegen::Sweep& s = fg.sweep;
    wchar_t title[64], line[96];
    if (s.kind == kWarpSweepAutomatic) {  // Automatic 2x's kick-in and headroom stepped, Automatic on throughout
        const double periodMs = static_cast<double>(fg.runtimePeriodNs) / 1e6;
        if (k > s.steps) {
            set_automatic(s.iniAutomatic, s.iniAutoBelow, s.iniAutoHeadroom);
            logf("framegen sweep: sweep done: the ini's Automatic settings again (framegen_automatic %d; %s)",
                 s.iniAutomatic ? 1 : 0, auto_thresholds_text(periodMs).c_str());
            std::swprintf(title, 64, L"Frame gen test done");
            std::swprintf(line, 96, L"Use 2x below %d%%, headroom %d%% (as set)", s.iniAutoBelow, s.iniAutoHeadroom);
        } else {
            const WarpSweepAuto st = warp_sweep_auto_step(k);
            set_automatic(true, st.belowPercent, st.headroomPercent);
            logf("framegen sweep: step %d of %d: Automatic, %s; now %s; the 'framegen automatic' window and switch "
                 "lines of this step are its numbers",
                 k, s.steps, auto_thresholds_text(periodMs).c_str(),
                 fg.automatic.mode() == FramegenAutomatic::Mode::Full ? "at the full rate" : "at 2x");
            std::swprintf(title, 64, L"Frame gen test step %d of %d", k, s.steps);
            std::swprintf(line, 96, L"Use 2x below %d%%, headroom %d%%", st.belowPercent, st.headroomPercent);
        }
        s.labelTitle = title;
        s.labelLine = line;
        ++s.labelSeq;
        return;
    }
    if (s.kind == kWarpSweepTrims) {  // the trims' A/B: frame generation and the trims alone stepped
        if (k > kWarpSweepSteps) {
            sweepTrimsOff.store(false);
            s.off.store(false);
            log_line("framegen sweep: sweep done: frame generation on, the trims as the ini has them");
            std::swprintf(title, 64, L"Frame gen test done");
            std::swprintf(line, 96, L"Frame gen on, trims as set");
        } else {
            const WarpSweepStep st = warp_sweep_step(k, kWarpSweepTrims);
            if (st.trims >= 0)
                sweepTrimsOff.store(st.trims == 0);
            const bool wasOff = s.off.exchange(!st.frameGen);
            logf("framegen sweep: step %d of %d: %s; trims %s (framegen_trim_counts %d, framegen_trim_flush %d, "
                 "framegen_trim_guard %d in the ini); the 'framegen cost' and 'framegen: real' lines of this step's "
                 "windows are its numbers%s",
                 k, kWarpSweepSteps, st.why, !st.frameGen ? "-" : st.trims == 0 ? "OFF" : "ON",
                 warpSettings.trimCounts ? 1 : 0, warpSettings.trimFlush ? 1 : 0, warpSettings.trimGuard ? 1 : 0,
                 st.frameGen == wasOff ? (st.frameGen ? " (frame generation armed again at the game's next xrWaitFrame)"
                                                      : " (frame generation disarmed at the game's next xrWaitFrame: "
                                                        "FramegenBlock::SweepOff)")
                                       : "");
            std::swprintf(title, 64, L"Frame gen test step %d of %d", k, kWarpSweepSteps);
            if (!st.frameGen)
                std::swprintf(line, 96, L"Frame gen OFF (real frames only)");
            else
                std::swprintf(line, 96, L"Frame gen on, trims %ls", st.trims == 0 ? L"OFF" : L"ON");
        }
        s.labelTitle = title;
        s.labelLine = line;
        ++s.labelSeq;
        return;
    }
    warpSettings.headRemoval = kWarpSweepHeadRemoval;
    warpSettings.softBlend = kWarpSweepSoftBlend;
    if (k > kWarpSweepSteps) {
        const WarpSweepStep two = warp_sweep_step(2);
        warpSettings.glassMode = two.glassMode;
        s.off.store(false);
        logf("framegen sweep: sweep done: step 2's settings again (frame generation on, framegen_glass_mode %d, "
             "head_removal %d, soft_blend %d); the ini's keys apply again from its next edit",
             two.glassMode, kWarpSweepHeadRemoval, kWarpSweepSoftBlend ? 1 : 0);
        std::swprintf(title, 64, L"Frame gen test done");
        std::swprintf(line, 96, L"Back on step 2: frame gen on, glass not held");
    } else {
        const WarpSweepStep st = warp_sweep_step(k);
        if (st.frameGen)
            warpSettings.glassMode = st.glassMode;
        const bool wasOff = s.off.exchange(!st.frameGen);
        char glass[48] = "";
        if (st.frameGen)
            std::snprintf(glass, sizeof(glass), ", framegen_glass_mode %d", st.glassMode);
        logf("framegen sweep: step %d of %d: %s; head_removal %d, soft_blend %d%s; the capture %.0f s in%s", k,
             kWarpSweepSteps, st.why, kWarpSweepHeadRemoval, kWarpSweepSoftBlend ? 1 : 0, glass,
             static_cast<double>(warp_sweep_capture_ns(s.stepNs)) / 1e9,
             st.frameGen == wasOff ? (st.frameGen ? " (frame generation armed again at the game's next xrWaitFrame)"
                                                  : " (frame generation disarmed at the game's next xrWaitFrame: "
                                                    "FramegenBlock::SweepOff)")
                                   : "");
        std::swprintf(title, 64, L"Frame gen test step %d of %d", k, kWarpSweepSteps);
        if (!st.frameGen)
            std::swprintf(line, 96, L"Frame gen OFF (real frames only)");
        else
            std::swprintf(line, 96, L"Frame gen on, glass %ls", st.glassMode ? L"held" : L"not held");
    }
    s.labelTitle = title;
    s.labelLine = line;
    ++s.labelSeq;
}

void framegen_sweep_poll() {
    if (!experiment.framegen)
        return;
    bool capture = false;
    {
        std::lock_guard guard(fg.mutex);
        Framegen::Sweep& s = fg.sweep;
        if (!s.on || !s.armed.load() || s.step > s.steps)
            return;
        const int64_t now = fg_qpc_ns();
        if (!s.startNs)
            s.startNs = now;
        const int k = warp_sweep_index(now - s.startNs, s.stepNs, s.steps);
        if (k != s.step) {
            s.step = k;
            s.stepStartNs = s.startNs + static_cast<int64_t>(k - 1) * s.stepNs;
            s.captured = false;
            sweep_apply(k);
        }
        if (s.kind == kWarpSweepTrims || s.kind == kWarpSweepAutomatic)
            s.captured = true;  // no capture (its dump stalls the game's thread inside a measured step)
        if (s.step <= s.steps && !s.captured && now - s.stepStartNs >= warp_sweep_capture_ns(s.stepNs)) {
            s.captured = true;
            capture = !s.off.load();
            if (!capture)  // nothing generated this step: the ring and its images would be the step before's
                logf("framegen sweep: step %d's capture not taken: frame generation is off this step (no slot between "
                     "made; the ring and its images would be the step before's)",
                     s.step);
        }
    }
    if (capture)
        framegen_dump(true);  // (takes the mutex itself)
}

unsigned framegen_sweep_label(std::wstring& title, std::wstring& line) {
    std::lock_guard guard(fg.mutex);
    title = fg.sweep.labelTitle;
    line = fg.sweep.labelLine;
    return fg.sweep.labelSeq;
}

void framegen_note_ini_applied() { iniAppliedNs.store(fg_qpc_ns(), std::memory_order_relaxed); }

int framegen_head_removal_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_head_removal", L"", text, 32, ini);
    return warp_head_removal_of(text);
}

void framegen_live_head_removal(int mode) {
    std::lock_guard guard(fg.mutex);
    if (sweep_holds_ini(mode, fg.sweep.iniSoftBlend, fg.sweep.iniGlassMode))
        return;
    if (warpSettings.headRemoval != mode) {
        logf("live: frame generation's head removal: framegen_head_removal %d (was %d): %s", mode,
             warpSettings.headRemoval, kWarpHeadRemovalNames[mode]);
        warpSettings.headRemoval = mode;
    }
}

int framegen_glass_mode_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_glass_mode", L"", text, 32, ini);
    return warp_glass_mode_of(text);
}

float framegen_glass_threshold_ini(const wchar_t* ini) {
    wchar_t text[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_glass_threshold", L"", text, 32, ini);
    return warp_glass_threshold_of(text);
}

void framegen_live_glass(int mode, float threshold) {
    std::lock_guard guard(fg.mutex);
    if (!sweep_holds_ini(fg.sweep.iniHeadRemoval, fg.sweep.iniSoftBlend, mode) && warpSettings.glassMode != mode) {
        logf("live: frame generation's glass mask: framegen_glass_mode %d (was %d): %s", mode, warpSettings.glassMode,
             glass_mode_text(mode));
        warpSettings.glassMode = mode;
    }
    if (warpSettings.glassThreshold != threshold) {
        logf("live: frame generation's glass threshold %.2f (was %.2f)", threshold, warpSettings.glassThreshold);
        warpSettings.glassThreshold = threshold;
    }
}

void framegen_live_reactive(float threshold, int bits, bool debugReactive) {
    std::lock_guard guard(fg.mutex);
    if (warpSettings.reactiveThreshold != threshold) {
        logf("live: frame generation's reactive threshold %.2f (was %.2f)%s", threshold, warpSettings.reactiveThreshold,
             reactive_bits() == kWarpReactiveThresholdMode ? ": frame N's own pixel kept where the game's reactive "
                                                             "mask is over it"
                                                           : " (not used: framegen_reactive_bits isn't threshold)");
        warpSettings.reactiveThreshold = threshold;
    }
    if (warpSettings.reactiveBits != bits) {
        warpSettings.reactiveBits = bits;
        logf("live: frame generation's reactive mask: frame N's own pixel %s", reactive_mode_text().c_str());
    }
    if (warpSettings.debugReactive != debugReactive) {
        warpSettings.debugReactive = debugReactive;
        logf("live: frame generation's debug reactive tint %s", debugReactive ? "on" : "off");
        reactive_legend_log();
    }
}

int framegen_auto_below_percent() { return warpSettings.autoBelowPercent; }

double framegen_refresh_hz() {
    const int64_t period = fg.runtimePeriodNs;
    return period > 0 ? 1e9 / static_cast<double>(period) : 0.0;
}

int framegen_osd_mode() {
    if (!experiment.framegen || !warpSettings.automatic)
        return 0;
    return fg.automatic.mode() == FramegenAutomatic::Mode::Full ? 2 : 1;
}

bool framegen_capture_on() { return warpSettings.capture; }

bool framegen_dump(bool sweepCapture) {
    if (!experiment.framegen)
        return false;
    const Fg12Own own(kFg12OwnDump);  // (D3D11On12: the multi-view service passes its D3D12 work through)
    std::lock_guard guard(fg.mutex);
    fg.dumpPressNs = fg_qpc_ns();  // (the stall line names a dump in its interval)
    // framegen_sweep: the files tagged with the step (sweepK; a press's sweepK-key; sweepdone once it's over)
    wchar_t sweepTag[24] = {};
    if (fg.sweep.on && fg.sweep.step >= 1) {
        if (fg.sweep.step > fg.sweep.steps)
            std::swprintf(sweepTag, 24, L"-sweepdone%s", sweepCapture ? L"" : L"-key");
        else
            std::swprintf(sweepTag, 24, L"-sweep%d%s", fg.sweep.step, sweepCapture ? L"" : L"-key");
    }
    const int n = static_cast<int>(std::min<uint64_t>(fg.ringCount, Framegen::kRing));
    logf("framegen: %s: the last %d slots between, oldest first (fraction from %s)%s%ls",
         sweepCapture ? "the sweep's automatic capture" : "the frame capture hotkey", n,
         warpSettings.gameFraction ? "the game's frame starts" : "the display times", sweepTag[0] ? "; files tagged " : "",
         sweepTag[0] ? sweepTag + 1 : L"");
    const uint64_t first = fg.ringCount - static_cast<uint64_t>(n);
    for (uint64_t q = first; q < fg.ringCount; ++q)
        log_slot("ring", fg.ring[q % Framegen::kRing]);
    {
        int skippedAfter = 0, late = 0;
        for (uint64_t q = first; q < fg.ringCount; ++q) {
            const Framegen::SlotRecord& r = fg.ring[q % Framegen::kRing];
            skippedAfter += !r.missed && r.nextPeriods > 1.5 ? 1 : 0;
            late += !r.missed && r.afterWakeMs > 10.0 ? 1 : 0;
        }
        logf("framegen: the ring's end (the hotkey pressed): %d slots with a refresh skipped right after them, %d "
             "submitted over 10 ms after their wake-up", skippedAfter, late);
    }
    // The slot that changed frame N's image most (of those read, within the images' window), and its neighbours' images.
    WarpPass& w = fg.warp;
    if (!warpSettings.capture || !w.snaps || !w.snapSlots) {
        logf("framegen: the glitch capture: no images (%s)", !warpSettings.capture ? "framegen_capture=0: the numbers only"
                                                           : "its images never made: no slot generated yet, or no memory");
        return true;
    }
    const int64_t dumpStart = fg_qpc_ns();
    const uint64_t imagesFrom = fg.ringCount > w.snapSlots ? fg.ringCount - w.snapSlots : 0;
    // Only the slots since the last press (its own stall on the game's thread made a long frame that was every later
    // press's worst: a test run's presses 21:31:24-28 wrote the same slot's images). The ring stopped if none came since.
    // (the two slots after it: the long frame the stall made and the one after it)
    const uint64_t since = w.dumpAtNs ? w.dumpRingCount + 2 : 0;
    if (w.dumpAtNs)
        logf("framegen: the glitch capture: %llu slots generated since the last press %.1f s ago (the ring %s); the "
             "images from the slots after it only (that press's own stall on the game's thread left out)",
             static_cast<unsigned long long>(fg.ringCount - std::min(fg.ringCount, w.dumpRingCount)),
             static_cast<double>(dumpStart - w.dumpAtNs) / 1e9,
             fg.ringCount > w.dumpRingCount ? "moving" : "STOPPED: no slot generated since (the game paused, or no fresh vectors)");
    uint64_t worst = UINT64_MAX;
    double worstShare = -1;
    for (uint64_t q = std::max({first, imagesFrom, since}); q < fg.ringCount; ++q) {
        const Framegen::SlotRecord& r = fg.ring[q % Framegen::kRing];
        if (r.missed || r.sampled <= 0)
            continue;
        const double share = static_cast<double>(r.changedOuter + r.changedFocus) / static_cast<double>(r.sampled);
        if (share > worstShare) {
            worstShare = share;
            worst = q;
        }
    }
    ID3D11Device* device = session_device();
    w.dumpRingCount = fg.ringCount;
    w.dumpAtNs = dumpStart;
    if (worst == UINT64_MAX || !device) {
        log_line("framegen: the glitch capture: no slot with its numbers read in the images' window (since the last press)");
        return true;
    }
    if (worst == w.dumpWorst)
        log_line("framegen: the glitch capture: the same slot as the last press (its images again)");
    w.dumpWorst = worst;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[32];
    std::swprintf(stamp, 32, L"%02u%02u%02u%s", t.wHour, t.wMinute, t.wSecond, sweepTag);
    int written = 0;
    // The worst slot's generated eyes and frame N, the slots either side's generated, the next slot's frame N (N+1).
    for (int k = -2; k <= 2; ++k) {
        const int64_t q = static_cast<int64_t>(worst) + k;
        if (q < static_cast<int64_t>(imagesFrom) || q >= static_cast<int64_t>(fg.ringCount))
            continue;
        const unsigned base = static_cast<unsigned>(q % w.snapSlots) * 2;
        const auto file = [&](const wchar_t* what) {
            wchar_t n[96];
            std::swprintf(n, 96, L"framegen-%s-slot%+d-%s.png", stamp, k, what);
            return std::wstring(n);
        };
        if (w.snapSeq.size() > base / 2 && w.snapSeq[base / 2] != static_cast<uint64_t>(q)) {
            logf("framegen: the glitch capture: slot%+d's images hold slot %llu, not %lld (not drawn for it): not written",
                 k, static_cast<unsigned long long>(w.snapSeq[base / 2]), static_cast<long long>(q));
            continue;
        }
        written += snap_write(device, context.Get(), base + 0, file(L"generated")) ? 1 : 0;
        written += snap_write(device, context.Get(), base + 1, file(L"frameN")) ? 1 : 0;
    }
    // The full-resolution crops: the slot that changed frame N most of those the crops still hold, and the newest.
    int cropsWritten = 0, diagsWritten = 0;
    std::string cropNote;
    if (w.crops) {
        uint64_t cropWorst = UINT64_MAX, newest = UINT64_MAX;
        double cropShare = -1;
        for (unsigned i = 0; i < kWarpCropSlots; ++i) {
            const uint64_t q = w.cropSeq[i];
            if (q == UINT64_MAX || q >= fg.ringCount || fg.ringCount - q > Framegen::kRing || q < since)
                continue;
            if (newest == UINT64_MAX || q > newest)
                newest = q;
            const Framegen::SlotRecord& r = fg.ring[q % Framegen::kRing];
            const double share = r.sampled > 0 ? static_cast<double>(r.changedOuter + r.changedFocus) / static_cast<double>(r.sampled) : 0;
            if (share > cropShare) {
                cropShare = share;
                cropWorst = q;
            }
        }
        for (const uint64_t q : {cropWorst, newest}) {
            if (q == UINT64_MAX || (q == newest && newest == cropWorst && cropsWritten))
                continue;
            const unsigned i = static_cast<unsigned>(q % kWarpCropSlots);
            const wchar_t* label = q == cropWorst ? L"crop-worst" : L"crop-newest";
            wchar_t names[2][96];
            std::swprintf(names[0], 96, L"framegen-%s-%s-generated.png", stamp, label);
            std::swprintf(names[1], 96, L"framegen-%s-%s-frameN.png", stamp, label);
            cropsWritten += crop_write(device, context.Get(), i * 2 + 0, names[0]) ? 1 : 0;
            cropsWritten += crop_write(device, context.Get(), i * 2 + 1, names[1]) ? 1 : 0;
            // Its diagnostic images (the same part of each eye, half the size each way), when drawn for that slot.
            if (w.diags && w.diagSeq[i] == q) {
                for (unsigned image = 0; image < kWarpDiagImages; ++image) {
                    wchar_t name[112];
                    std::swprintf(name, 112, L"framegen-%s-%s-%s.png", stamp, label, kWarpDiagNames[image]);
                    diagsWritten += diag_write(device, context.Get(), i * kWarpDiagImages + image, name) ? 1 : 0;
                }
            }
            char line[256];
            std::snprintf(line, sizeof(line), "%s%ls: %llu slots before the press, changed %.2f%%, left eye's crop at uv %.3f,%.3f, "
                          "right eye's %.3f,%.3f",
                          cropNote.empty() ? "" : "; ", label, static_cast<unsigned long long>(fg.ringCount - q),
                          100.0 * std::max(0.0, q == cropWorst ? cropShare : 0.0), w.cropPart[i][0][0], w.cropPart[i][0][1],
                          w.cropPart[i][1][0], w.cropPart[i][1][1]);
            cropNote += line;
        }
    }
    log_slot("worst", fg.ring[worst % Framegen::kRing]);
    if (w.diags)
        logf("framegen: the glitch capture's diagnostic images: %d, framegen-%ls-crop-*-{vectors,head,push,path}.png, the "
             "same part of each eye as its crop at half the size each way, both eyes side by side. vectors (the game's, "
             "as made) and head (head_vector as subtracted, framegen_head_removal %d: %s; 0 shows it as made): red 0.5 + "
             "x/32, green 0.5 + y/32 in output px (x right, y down, towards N-1; +-16 px at the ends; grey-yellow 0.5,0.5 "
             "is still), blue the texel's distance (1 under 1.5 m: car-attached, 0.5 between, 0 past 20 m or the sky); "
             "the focus view's own inside its box. push (what the warp moved, the slot's fraction, head taken out): red "
             "0.5 + x/16, green 0.5 + y/16, blue its length/16. path: grey still (frame N's pixel), green gathered "
             "along its push (dark green under 0.1 px), magenta a depth edge's two layers, red the gather unsettled or "
             "surfaces apart (blended with frame N's), cyan the colour check (frame N's held), blue the glass mask held, "
             "yellow the reactive flags held, white the game's UI; mixed by their weights",
             diagsWritten, stamp, warpSettings.headRemoval, kWarpHeadRemovalNames[warpSettings.headRemoval]);
    const std::wstring dir = (std::filesystem::path(log_directory()) / L"captures").wstring();
    logf("framegen: the glitch capture's full-resolution crops (%ux%u of each eye around the focus box's centre, both eyes "
         "side by side): %d images, framegen-%ls-crop-*.png%s%s",
         kWarpCropW, kWarpCropH, cropsWritten, stamp, cropNote.empty() ? " (none: no slot in the crops since the last press)" : ": ",
         cropNote.c_str());
    logf("framegen: the glitch capture: %d images around the slot that changed frame N most (%.2f%% of counted pixels; "
         "slot+0), saved to %ls as framegen-%ls-slot*.png (-2..+2: the generated eyes and that slot's frame N, both eyes "
         "side by side, a sixteenth of their size)%s",
         written, 100.0 * worstShare, dir.c_str(), stamp, written ? "" : " (none written: see the lines above)");
    logf("framegen: the glitch capture took %.0f ms on the game's thread (a stall of its own: the next press leaves the "
         "slots before it out)",
         static_cast<double>(fg_qpc_ns() - dumpStart) / 1e6);
    return true;
}

bool framegen_osd(double& realFps, double& totalFps, double& slotGpuMs, double& refreshMs) {
    static uint64_t lastReal = 0, lastGenerated = 0;
    static int64_t lastAt = 0;
    const int64_t now = qpc_now();
    const uint64_t real = fg.osdReal.load(std::memory_order_relaxed);
    const uint64_t generated = fg.osdGenerated.load(std::memory_order_relaxed);
    const double seconds = lastAt ? static_cast<double>(now - lastAt) * cpu.msPerTick / 1000.0 : 0.0;
    const uint64_t realCount = real - lastReal, generatedCount = generated - lastGenerated;
    lastReal = real, lastGenerated = generated, lastAt = now;
    realFps = totalFps = 0;
    slotGpuMs = fg.osdSlotGpuMs.load(std::memory_order_relaxed);
    const int64_t period = fg.osdPeriodNs.load(std::memory_order_relaxed);
    refreshMs = period > 0 ? static_cast<double>(period) / 1e6 : 0.0;
    if (!experiment.framegen || seconds <= 0.05 || seconds > 10 || generatedCount == 0)
        return false;
    realFps = static_cast<double>(realCount) / seconds;
    totalFps = static_cast<double>(realCount + generatedCount) / seconds;
    return true;
}

bool framegen_wait(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state, bool vectorXr,
                   XrResult& result, double& waitMs) {
    if (!experiment.framegen || !state)
        return false;
    FramegenGuards g;
    g.wanted = true;
    g.cpuSettings = experiment.cpuSettings;
    g.vectors = game && game->framegen_caps().vectors;
    g.composited = experiment.views4 && experiment.views4ComposeD3D11 && game->qvfr_separate_views();
    g.composedD3D12 = !g.composited && framegen_d3d12_composited();
    g.nativeQuad = nativeQuad.active;
    g.turbo = experiment.turbo.load(std::memory_order_relaxed);
    g.vectorXr = vectorXr;
    g.chained = (info && info->next) || state->next;
    g.waitThread = GetCurrentThreadId();
    g.endThread = fg.endThread.load();
    fg.waitThread = g.waitThread;
    g.automatic = warpSettings.automatic;
    g.sweepOff = fg.sweep.off.load();
    g.menuOff = menuOff.load(std::memory_order_relaxed);
    const int64_t entryNs = fg_qpc_ns();  // (split threads: the game's hold for its slot counts from here)
    std::unique_lock guard(fg.mutex);
    fg.session = session;
    // Automatic's decision under the mutex: on split threads the ending thread makes it (framegen_real_ended) while this
    // thread waits.
    g.automaticIdle = framegen_automatic_idle();
    g.failed = fg.pacer.gave_up();
    const FramegenBlock b = framegen_block(g);
    const FramegenThreadChoice threads = framegen_threads(g.waitThread, g.endThread, g.composedD3D12);
    log_threads_once(g.endThread, g.endThread && g.endThread != g.waitThread);
    if (b != fg.shown && b == FramegenBlock::None && g.composedD3D12)
        log_line(framegen_d3d12_log_line());
    if (b != fg.shown) {
        log_line(framegen_log_line(b));
        fg.shown = b;
    }
    fg.armed = b == FramegenBlock::None;
    fg.split = fg.armed && threads.threads == FramegenThreads::Split;
    if (fg.split && !fg.splitLogged) {
        fg.splitLogged = true;
        logf("framegen: split threads: the game waits for frames on thread %lu and ends them on thread %lu: the slot "
             "between is made on the ending thread right after the game's xrEndFrame (the runtime's xrWaitFrame, "
             "xrBeginFrame, the warp, xrEndFrame), the game's next xrWaitFrame held until it is submitted (at most %lld "
             "ms; the slot's wait started early on the layer's worker at the game's xrBeginFrame); %s",
             static_cast<unsigned long>(g.waitThread), static_cast<unsigned long>(g.endThread),
             static_cast<long long>(kSplitHoldLimitMs),
             g.automatic ? "Automatic 2x (its need per thread: the waiting thread's work outside xrWaitFrame, the ending "
                           "thread's xrBeginFrame to xrEndFrame; the full rate disarms live, as the sweep's off step)"
                         : "Fixed 2x");
        if (fg.pacer.cover && !fg.splitCoverLogged) {
            fg.splitCoverLogged = true;
            log_line("framegen: split threads: late-frame cover (framegen_cover=1) on: a refresh-late frame's next slot "
                     "is covered on the ending thread so the game keeps two periods for its next frame");
        }
    }
    // Split threads: a slot between owed (the frame handed out last, armed), or its state handed over: the game's
    // wait goes the split way whatever the decision now (the ending thread finds the slot owed, or the runtime has a
    // wait the game's frame must begin).
    const bool splitPath = fg.split || fg.pacer.owed() || fg.pacer.handoff();
    // Disarmed with an early wait pending: its state is the game's (the runtime has a wait not yet begun).
    if (!fg.armed && !fg.pacer.pending() && !splitPath) {
        if (fg.pacer.kept())
            forget_kept();
        return false;
    }
    const FramegenPacer::Runtime rt = runtime_for(session);
    if (splitPath) {
        // Held until the ending thread made the slot owed for the game's last frame (or let go at the limit: its
        // xrEndFrame isn't coming in step).
        bool letGo = false;
        if (fg.pacer.owed() &&
            !fg.splitCv.wait_for(guard, std::chrono::milliseconds(kSplitHoldLimitMs), [] { return !fg.pacer.owed(); }))
            letGo = true;
        const int64_t heldNs = fg_qpc_ns() - entryNs;
        if (letGo || heldNs > FramegenPacer::kThrottleMinNs)
            fg.pacer.split_held(heldNs, letGo);
        if (letGo && fg.splitLetGoLogged < kSplitLetGoLogged) {
            ++fg.splitLetGoLogged;
            logf("framegen: split threads: the game's xrWaitFrame held %.1f ms for its slot between and the game's "
                 "xrEndFrame for its last frame hadn't come (let go %d of %d logged): the game waits on its own; that "
                 "frame's end makes no slot",
                 static_cast<double>(heldNs) / 1e6, fg.splitLetGoLogged, kSplitLetGoLogged);
        }
        const int64_t t0 = qpc_now();
        FramegenPacer::Waited w;
        result = fg.pacer.split_wait(fg.armed, rt, *state, w);
        waitMs = (qpc_now() - t0) * cpu.msPerTick + static_cast<double>(heldNs) / 1e6;
        if (XR_SUCCEEDED(result) && state->shouldRender && w.kind != FramegenPacer::Kind::PassThrough) {
            const int64_t period = fg.runtimePeriodNs > 0 ? fg.runtimePeriodNs : state->predictedDisplayPeriod;
            const int64_t interpExtra = fg.armed && warpSettings.mode == FramegenMode::Interpolate && period > 0 ? period : 0;
            frame_latency_waited(state->predictedDisplayTime, fg.armed, interpExtra);
        }
        if (fg.splitGeneratedTime > 0 && w.kind == FramegenPacer::Kind::Real && XR_SUCCEEDED(result) &&
            fg.ringCount > 0 && state->predictedDisplayPeriod > 0) {
            // The runtime's next slot after the generated one (the game's): one period on, or a refresh skipped after it.
            Framegen::SlotRecord& r = fg.ring[(fg.ringCount - 1) % Framegen::kRing];
            if (r.slot == fg.splitGeneratedTime)
                r.nextPeriods = static_cast<double>(state->predictedDisplayTime - fg.splitGeneratedTime) /
                                static_cast<double>(state->predictedDisplayPeriod);
        }
        fg.splitGeneratedTime = 0;
        if (w.kind == FramegenPacer::Kind::Missed) {
            log_miss(w);
            Framegen::SlotRecord m;
            m.missed = true;
            m.atMs = static_cast<int64_t>(static_cast<double>(qpc_now()) * cpu.msPerTick);
            m.real = fg.realTime;
            m.previousReal = fg.previousRealTime;
            ring_add(m);
        }
        const FramegenPacer::Stats& s = fg.pacer.stats();
        if (s.real + s.generated + s.missed + s.passThrough >= 900)
            log_stats();
        return true;
    }
    const int64_t t0 = qpc_now();
    FramegenPacer::Waited w;
    result = fg.pacer.wait(fg.armed, rt, *state, w);
    waitMs = (qpc_now() - t0) * cpu.msPerTick;
    // Frame latency: every frame the game renders for the runtime's display time it got (2x's real frames too: the
    // generated slot's wait hands the game the runtime's next state), recorded at its xrBeginFrame.
    if (XR_SUCCEEDED(result) && state->shouldRender && w.kind != FramegenPacer::Kind::PassThrough) {
        const int64_t period = fg.runtimePeriodNs > 0 ? fg.runtimePeriodNs : state->predictedDisplayPeriod;
        const int64_t interpExtra = fg.armed && warpSettings.mode == FramegenMode::Interpolate && period > 0 ? period : 0;
        frame_latency_waited(state->predictedDisplayTime, fg.armed, interpExtra);
    }
    if (w.kind == FramegenPacer::Kind::Generated && fg.ringCount > 0 && w.generatedTime > 0 && state->predictedDisplayPeriod > 0) {
        // The runtime's next slot after the generated one (the game's): one period on, or a refresh skipped after it.
        Framegen::SlotRecord& r = fg.ring[(fg.ringCount - 1) % Framegen::kRing];
        if (r.slot == w.generatedTime)
            r.nextPeriods = static_cast<double>(state->predictedDisplayTime - w.generatedTime) /
                            static_cast<double>(state->predictedDisplayPeriod);
    }
    if (w.kind != FramegenPacer::Kind::Real)
        fg.kept = KeptFrame{};  // shown (or skipped): the textures it holds let go
    if (w.kind == FramegenPacer::Kind::Missed) {
        log_miss(w);
        Framegen::SlotRecord m;
        m.missed = true;
        m.atMs = static_cast<int64_t>(static_cast<double>(qpc_now()) * cpu.msPerTick);
        m.real = fg.realTime;
        m.previousReal = fg.previousRealTime;
        ring_add(m);
    }
    const FramegenPacer::Stats& s = fg.pacer.stats();
    if (s.real + s.generated + s.missed + s.passThrough >= 900)
        log_stats();
    return true;
}

void framegen_began(XrSession session) {
    if (!experiment.framegen)
        return;
    std::lock_guard guard(fg.mutex);
    const DWORD self = GetCurrentThreadId();
    fg.beginThread = self;
    // Split threads: the real frame's GPU time only where the frame also ends (as on plain eyes; the D3D11On12 context
    // is the layer's own, but the timestamps mark the ending thread's frame); the early wait for the slot between starts
    // here too, joined on the ending thread (split_began).
    const bool contextHere = !fg.split || self == fg.endThread.load();
    if (fg.split && !fg.splitBeginLogged) {
        fg.splitBeginLogged = true;
        logf("framegen: split threads: the game begins its frames on thread %lu (%s)", static_cast<unsigned long>(self),
             contextHere ? "the ending thread: the real frame's GPU time measured there"
                         : "not the ending thread: the real frame's GPU time not measured");
    }
    if (contextHere && (fg.armed || framegen_automatic_idle()))  // (Automatic at the full rate: the real frame's GPU time)
        frame_gpu_mark(true);
    fg.previousBeginNs = fg.beginNs;  // the game's frame starts: its simulation's step (gameFraction)
    fg.beginNs = fg_qpc_ns();
    if (fg.previousBeginNs > 0 && fg.beginNs > fg.previousBeginNs)
        fg.beginIntervals.push(fg.beginNs - fg.previousBeginNs);
    if (fg.split)
        fg.pacer.split_began(runtime_for(session));
    else
        fg.pacer.began(fg.armed, runtime_for(session));
}

void framegen_session_ended(XrSession session) {
    frame_latency_end();
    std::lock_guard guard(fg.mutex);
    if (fg.pacer.owed() || fg.pacer.handoff())
        log_line("framegen: split threads: a slot between owed or a state handed over dropped at xrEndSession");
    if (fg.pacer.drain(runtime_for(session)))  // (clears the split threads' owed slot and handover too)
        log_line("framegen: an early wait joined at xrEndSession");
    forget_kept();
    fg.splitCv.notify_all();  // a wait held for its slot goes on its own
}

void framegen_session_destroyed() {
    std::lock_guard guard(fg.mutex);
    if (fg.pacer.pending())
        fg.pacer.drain(runtime_for(XR_NULL_HANDLE));  // only joins the worker's wait
    fg.early.stop();
    const FramegenPacer::Stats& s = fg.pacer.stats();
    if (s.real + s.generated + s.missed + s.passThrough > 0)
        log_stats();
    forget_kept();
    fg.pacer.reset();
    for (OwnChain& c : fg.own)
        if (c.chain)
            next.DestroySwapchain(c.chain);
    fg.own.clear();
    for (Retired& r : fg.retired)
        next.DestroySwapchain(r.chain);
    fg.retired.clear();
    fg.gpu = GpuTiming{};
    fg.frameGpu = GpuTiming{};
    fg.warp = WarpPass{};
    framegen_d3d12_session_destroyed();  // its wrappers and device (fg.warp's views of them gone above)
    fg.missesLogged = 0;
    fg.endThread = 0;
    fg.realTime = fg.previousRealTime = 0;
    fg.beginNs = fg.previousBeginNs = 0;
    fg.beginIntervals.reset();
    fg.frameTimeSourceLogged = false;
    fg.armed = false;
    fg.loggedFirst = false;
    fg.threadsLogged = false;
    fg.eyeRecord[0] = fg.eyeRecord[1] = Framegen::EyeRecord{};
    fg.headLogged = false;
    fg.split = fg.splitLogged = fg.splitCoverLogged = fg.splitBeginLogged = false;
    fg.splitSlotsLogged = fg.splitLetGoLogged = 0;
    fg.splitGeneratedTime = 0;
    fg.stallsLogged = fg.stallsWindowLogged = 0;
    fg.stallWindowNs = 0;
    fg.stalls = fg.stallsSession = 0;
    fg.stallMaxMs = 0;
    fg.lastSlot = Framegen::LastSlot{};
    fg.lastRealEndNs = 0;
    fg.waitThread = fg.beginThread = 0;
    fg.session = XR_NULL_HANDLE;
    fg.splitCv.notify_all();
}

namespace {

// Drops a kept frame (and a candidate) that `match` says shows a handle about to go.
template <class Match>
void drop_matching(Match match) {
    std::lock_guard guard(fg.mutex);
    if (match(fg.kept)) {
        fg.kept = KeptFrame{};
        fg.pacer.drop();
    }
    if (match(fg.candidate)) {
        fg.candidate = KeptFrame{};
        fg.candidateReady = false;
    }
}

}  // namespace

void framegen_swapchain_destroyed(XrSwapchain chain) {
    // ACE's eye chain takes the layer's D3D12 output chain with it (session.cpp): a kept frame showing that goes too.
    const XrSwapchain output = framegen_d3d12_output_of(chain);
    drop_matching([chain, output](const KeptFrame& k) {
        return std::find(k.chains.begin(), k.chains.end(), chain) != k.chains.end() ||
               (output && std::find(k.chains.begin(), k.chains.end(), output) != k.chains.end());
    });
    std::lock_guard guard(fg.mutex);
    framegen_d3d12_chain_destroyed(output ? output : chain);
}

void framegen_space_destroyed(XrSpace space) {
    drop_matching([space](const KeptFrame& k) { return std::find(k.spaces.begin(), k.spaces.end(), space) != k.spaces.end(); });
}

void framegen_copy_for_runtime(const std::string& runtime, bool sharesReleased) {
    const int ini = copyBeforeReleaseIni.load();
    const bool on = ini < 0 ? sharesReleased : ini == 1;
    copyBeforeRelease.store(on);
    if (!experiment.framegen) return;
    // The warp's source is frame N's composed image; a runtime that shares a released image (Varjo's) gives black there.
    logf("framegen: the warp reads %s (runtime %s%s; [experiment] framegen_copy_before_release=%s)",
         on ? "a copy taken before release" : "the released output image",
         runtime.empty() ? "(unknown)" : runtime.c_str(),
         sharesReleased ? ", which shares a released image with its compositor" : "",
         ini < 0    ? "auto"
         : ini == 1 ? "1"
                    : "0");
    if (on && experiment.replayCompose)
        log_line(
            "framegen: copy before release: not on the D3D12 path (ACE's replay compose): its warp still reads "
            "the released output image");
}

bool framegen_copy_before_release() {
    return copyBeforeRelease.load(std::memory_order_relaxed);
}

void framegen_configure(const wchar_t* ini) {
    FramegenWarpSettings w;
    wchar_t modeText[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_mode", L"extrapolate", modeText, 32, ini);
    w.mode = warp_mode_of(modeText);
    w.motionLimitPercent =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_motion_limit", 10, ini)), 1, 50);
    w.suppression = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_suppression", 90, ini)), 0, 100);
    w.debug = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_debug", 0, ini)), 0, 2);
    // framegen_head=1: the head's motion to the slot drawn by the warp (FramegenWarpSettings::head); 0, the default:
    // frame N's pose submitted, the runtime reprojects the head.
    w.head = GetPrivateProfileIntW(L"experiment", L"framegen_head", 0, ini) != 0;
    // framegen_fraction=display: the push's fraction from the display times, else the game's frame starts.
    wchar_t fraction[32] = {};
    GetPrivateProfileStringW(L"experiment", L"framegen_fraction", L"game", fraction, 32, ini);
    w.gameFraction = _wcsicmp(fraction, L"display") != 0;
    // framegen_capture=1: the glitch capture (images of the last ~4 s, written on the frame capture hotkey).
    w.capture = GetPrivateProfileIntW(L"experiment", L"framegen_capture", 0, ini) != 0;
    // framegen_cover=0: a refresh-late real frame's next slot left to the game (before framegen14).
    w.cover = GetPrivateProfileIntW(L"experiment", L"framegen_cover", 1, ini) != 0;
    // framegen_automatic=1: Automatic 2x (FramegenAutomatic); 0 Fixed 2x.
    w.automatic = GetPrivateProfileIntW(L"experiment", L"framegen_automatic", 0, ini) != 0;
    w.autoBelowPercent = ini_int(ini, kFramegenAutoBelow);
    w.autoHeadroomPercent = ini_int(ini, kFramegenAutoHeadroom);
    w.autoCycleSeconds =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_auto_cycle_s", 0, ini)), 0, 600);
    w.reactiveThreshold = framegen_reactive_threshold_ini(ini);
    w.reactiveBits = framegen_reactive_bits_ini(ini);
    w.debugReactive = framegen_debug_reactive_ini(ini);
    w.glassMode = framegen_glass_mode_ini(ini);
    w.glassThreshold = framegen_glass_threshold_ini(ini);
    w.headRemoval = framegen_head_removal_ini(ini);
    w.softBlend = framegen_soft_blend_ini(ini);
    w.disocclusionBg = framegen_disocclusion_bg_ini(ini);
    // framegen_diag=1 (or framegen_debug over 0): the diagnostic lines and their read-backs (FramegenWarpSettings::diag).
    w.diag = w.debug > 0 || GetPrivateProfileIntW(L"experiment", L"framegen_diag", 0, ini) != 0;
    // The D3D12 backend's trims (FramegenWarpSettings::trimCounts and the rest), each on unless its key says 0.
    w.trimCounts = GetPrivateProfileIntW(L"experiment", L"framegen_trim_counts", 1, ini) != 0;
    w.trimFlush = GetPrivateProfileIntW(L"experiment", L"framegen_trim_flush", 1, ini) != 0;
    w.trimGuard = GetPrivateProfileIntW(L"experiment", L"framegen_trim_guard", 1, ini) != 0;
    // framegen_copy_before_release: unset (99) auto, decided per runtime at xrCreateSession; 1 / 0 forced.
    {
        const UINT copyIni = GetPrivateProfileIntW(L"experiment", L"framegen_copy_before_release", 99, ini);
        copyBeforeReleaseIni.store(copyIni == 99 ? -1 : copyIni != 0 ? 1 : 0);
    }
    const bool nativeD3D12 = GetPrivateProfileIntW(L"experiment", L"framegen_d3d12_native", 1, ini) != 0;
    framegen_d3d12_configure(nativeD3D12);
    // framegen_sweep (a test, framegen_sweep_poll): 1 the trims' A/B, 2 the glass hold's (warp_sweep_step), 3 Automatic's
    // settings (warp_sweep_auto_step).
    const int sweepKind =
        warp_sweep_kind_of(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_sweep", 0, ini)));
    const bool sweepOn = sweepKind != 0;
    const int sweepSeconds =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"framegen_sweep_seconds", 60, ini)), 10, 600);
    std::lock_guard guard(fg.mutex);
    warpSettings = w;
    fg.sweep.on = sweepOn;
    fg.sweep.kind = sweepKind;
    fg.sweep.steps = warp_sweep_steps(sweepKind);
    fg.sweep.iniAutomatic = w.automatic;
    fg.sweep.iniAutoBelow = w.autoBelowPercent;
    fg.sweep.iniAutoHeadroom = w.autoHeadroomPercent;
    sweepTrimsOff.store(false);
    fg.sweep.stepNs = static_cast<int64_t>(sweepSeconds) * 1'000'000'000;
    fg.sweep.iniHeadRemoval = w.headRemoval;
    fg.sweep.iniSoftBlend = w.softBlend;
    fg.sweep.iniGlassMode = w.glassMode;
    fg.automatic.belowShare = w.autoBelowPercent / 100.0;
    fg.automatic.headroomShare = w.autoHeadroomPercent / 100.0;
    fg.automatic.cycleNs = static_cast<int64_t>(w.autoCycleSeconds) * 1'000'000'000;
    fg.pacer.cover = w.cover && w.mode != FramegenMode::Copy;
    logf("experiment: framegen %s 2x, %s (motion limit %d%% of the view's width, suppression %d, reactive threshold %.2f "
         "(live), debug %d, the head's motion to the slot %s, the push's fraction %s, late-frame cover %s)%s",
         w.automatic ? "Automatic" : "Fixed",
         w.mode == FramegenMode::Copy          ? "the slot between a copy of the last frame"
         : w.mode == FramegenMode::Interpolate ? "Picture Perfect (bidirectional interpolation between N-1 and N)"
                                               : "Lowest Latency (extrapolated half a game frame on)",
         w.motionLimitPercent, w.suppression, w.reactiveThreshold, w.debug,
         w.head ? "drawn by the warp, the slot's predicted pose submitted" : "left to the runtime (frame N's pose)",
         w.gameFraction ? "from the game's frame starts (0.35-0.65)" : "from the display times (0.2-1)",
         w.cover ? "on" : "off",
         w.automatic ? (w.autoCycleSeconds ? " (Automatic: a test cycle, the two states in turn)"
                                           : " (Automatic: the full rate while the game holds it)")
                     : "");
    logf("experiment: framegen's reactive mask: frame N's own pixel %s; debug tint (framegen_debug_reactive) %s",
         reactive_mode_text().c_str(), w.debugReactive ? "on" : "off");
    reactive_legend_log();
    logf("experiment: framegen's glass mask (a game that gives the scene before and after its translucent layers: ACE): "
         "framegen_glass_mode %d, %s; threshold %.2f (framegen_glass_threshold; both live); framegen_debug_reactive "
         "shows it cyan",
         w.glassMode, glass_mode_text(w.glassMode), w.glassThreshold);
    logf("experiment: framegen's head removal (a game whose vectors carry the head's own motion: ACE): "
         "framegen_head_removal %d, %s (live: 0 off, 1 as made, 2 y flipped, 3 x flipped, 4 halved, 5 doubled, 6 the "
         "poses swapped); the head removal check's lines weigh them all once a stats window%s",
         w.headRemoval, kWarpHeadRemovalNames[w.headRemoval],
         w.diag ? "" : " (with framegen_diag=1 or framegen_debug over 0: off now)");
    logf("experiment: framegen_diag %d: the head removal check, the reactive mask's read-back and bytes, the glass line %s",
         w.diag ? 1 : 0, w.diag ? "each stats window" : "off (framegen_diag=1 or framegen_debug over 0 for them)");
    logf("experiment: framegen_warp_soft_blend %d (live): %s; framegen_disocclusion_bg %d (%s)", w.softBlend ? 1 : 0,
         soft_blend_text(w.softBlend), w.disocclusionBg ? 1 : 0,
         w.disocclusionBg ? "disoccluded pixels keep background read(p)" : "disoccluded pixels blend to read(q)");
    logf("experiment: frame generation's trims on the D3D12 backend (ACE; LMU's D3D11 path never): framegen_trim_counts "
         "%d (the warp's counters from every %uth pixel, not every %uth), framegen_trim_flush %d (one D3D11On12 flush a "
         "slot), framegen_trim_guard %d (the context cleared, not saved and restored); the 'framegen cost' line each stats "
         "window",
         w.trimCounts ? 1 : 0, warp_count_every(kWarpCountMaskTrimmed), warp_count_every(kWarpCountMaskDefault),
         w.trimFlush ? 1 : 0, w.trimGuard ? 1 : 0);
    if (sweepKind == kWarpSweepTrims)
        logf("experiment: framegen_sweep 1 (the trims' A/B): %d steps of %d s (framegen_sweep_seconds) from the first stats "
             "window with eyes warped: 1 and 4 frame generation on, every trim on; 2 and 5 on, every trim off (as "
             "ace-framegen-final2); 3 and 6 frame generation off (the baseline); then on with the ini's trims; a headset "
             "notice each step; no capture",
             kWarpSweepSteps, sweepSeconds);
    if (sweepKind == kWarpSweepGlass)
        logf("experiment: framegen_sweep 2: %d steps of %d s (framegen_sweep_seconds) from the first stats window with "
             "eyes warped: 1 frame generation off (real frames only); 2 on, framegen_glass_mode 0 (nothing held); 3 on, "
             "framegen_glass_mode 1 (the glass held); 4 off; 5 as 2; 6 as 3; then step 2 again; head_removal 1 and "
             "soft_blend 1 throughout; a capture %.0f s into each step with frame generation on (files tagged sweepK); "
             "the ini's head removal, soft blend and glass mode left meanwhile",
             kWarpSweepSteps, sweepSeconds, static_cast<double>(warp_sweep_capture_ns(fg.sweep.stepNs)) / 1e9);
    if (sweepKind == kWarpSweepAutomatic) {
        std::string steps;
        for (int k = 1; k <= fg.sweep.steps; ++k) {
            const WarpSweepAuto st = warp_sweep_auto_step(k);
            steps += (k > 1 ? "; " : "") + std::to_string(k) + " below " + std::to_string(st.belowPercent) +
                     "% headroom " + std::to_string(st.headroomPercent) + "%";
        }
        logf("experiment: framegen_sweep 3 (Automatic's settings): %d steps of %d s (framegen_sweep_seconds) from the "
             "first stats window with eyes warped, Automatic on throughout: %s; then the ini's settings again; a headset "
             "notice each step; no capture; the ini's Automatic keys left meanwhile",
             fg.sweep.steps, sweepSeconds, steps.c_str());
    }
    if (w.automatic)
        logf("framegen: Automatic: %s (the return rule: framegen.h FramegenAutomatic)",
             auto_thresholds_text(0).c_str());
}

bool framegen_d3d11_interp_warp_selftest() {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL fl{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, &fl,
                                 &context)))
        return false;

    ComPtr<ID3DBlob> vsBlob, pushBlob, distBlob, interpBlob, err;
    if (FAILED(D3DCompile(kWarpShader, sizeof(kWarpShader) - 1, "fg11-warp", nullptr, nullptr, "vs", "vs_5_0", 0, 0,
                          &vsBlob, &err)) ||
        FAILED(D3DCompile(kWarpShader, sizeof(kWarpShader) - 1, "fg11-warp", nullptr, nullptr, "push_ps", "ps_5_0", 0, 0,
                          &pushBlob, &err)) ||
        FAILED(D3DCompile(kInterpShader, sizeof(kInterpShader) - 1, "fg11-interp", nullptr, nullptr, "dist_ps", "ps_5_0",
                          0, 0, &distBlob, &err)) ||
        FAILED(D3DCompile(kInterpShader, sizeof(kInterpShader) - 1, "fg11-interp", nullptr, nullptr, "interp_ps",
                          "ps_5_0", 0, 0, &interpBlob, &err)))
        return false;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> pushPs, distPs, interpPs;
    ComPtr<ID3D11Buffer> cb, countsBuf;
    ComPtr<ID3D11UnorderedAccessView> countsUav;
    ComPtr<ID3D11SamplerState> sampler;
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(WarpConstants), cbd.Usage = D3D11_USAGE_DEFAULT, cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC cntd{};
    cntd.ByteWidth = kWarpCountsTotal * 4, cntd.Usage = D3D11_USAGE_DEFAULT, cntd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    cntd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
    uavd.Format = DXGI_FORMAT_R32_TYPELESS, uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavd.Buffer.NumElements = kWarpCountsTotal, uavd.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)) ||
        FAILED(device->CreatePixelShader(pushBlob->GetBufferPointer(), pushBlob->GetBufferSize(), nullptr, &pushPs)) ||
        FAILED(device->CreatePixelShader(distBlob->GetBufferPointer(), distBlob->GetBufferSize(), nullptr, &distPs)) ||
        FAILED(device->CreatePixelShader(interpBlob->GetBufferPointer(), interpBlob->GetBufferSize(), nullptr, &interpPs)) ||
        FAILED(device->CreateBuffer(&cbd, nullptr, &cb)) ||
        FAILED(device->CreateBuffer(&cntd, nullptr, &countsBuf)) ||
        FAILED(device->CreateUnorderedAccessView(countsBuf.Get(), &uavd, &countsUav)) ||
        FAILED(device->CreateSamplerState(&sd, &sampler)))
        return false;

    constexpr unsigned kW = 256, kH = 128, kDistW = kW / 4, kDistH = kH / 4;
    const auto make_tex = [&](unsigned w, unsigned h, DXGI_FORMAT fmt, UINT bind, D3D11_USAGE usage, UINT cpuAccess,
                              ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>* srv,
                              ComPtr<ID3D11RenderTargetView>* rtv) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w, td.Height = h, td.MipLevels = 1, td.ArraySize = 1, td.Format = fmt, td.SampleDesc.Count = 1;
        td.Usage = usage, td.BindFlags = bind, td.CPUAccessFlags = cpuAccess;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &tex)))
            return false;
        if (srv && FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, &(*srv))))
            return false;
        if (rtv && FAILED(device->CreateRenderTargetView(tex.Get(), nullptr, &(*rtv))))
            return false;
        return true;
    };

    ComPtr<ID3D11Texture2D> colorPrev, colorNow, depthPrev, depthNow, motionNow, uiTex, pushTex, prevDistTex, outTex,
        stagingOut;
    ComPtr<ID3D11ShaderResourceView> colorPrevSrv, colorNowSrv, depthPrevSrv, depthNowSrv, motionNowSrv, uiSrv, pushSrv,
        prevDistSrv;
    ComPtr<ID3D11RenderTargetView> pushRtv, prevDistRtv, outRtv;
    if (!make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, colorPrev,
                  &colorPrevSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, colorNow,
                  &colorNowSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, depthPrev,
                  &depthPrevSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, depthNow,
                  &depthNowSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R32G32_FLOAT, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, motionNow,
                  &motionNowSrv, nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, uiTex, &uiSrv,
                  nullptr) ||
        !make_tex(kW, kH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                  D3D11_USAGE_DEFAULT, 0, pushTex, &pushSrv, &pushRtv) ||
        !make_tex(kDistW, kDistH, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                  D3D11_USAGE_DEFAULT, 0, prevDistTex, &prevDistSrv, &prevDistRtv) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0, outTex, nullptr,
                  &outRtv) ||
        !make_tex(kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, stagingOut,
                  nullptr, nullptr))
        return false;

    struct Scene {
        const char* name;
        int prevX0, prevY0, carW, carH;
        int dx, dy;
        int roadDx, roadDy;
        bool withHud;
    };
    const Scene scenes[] = {
        {"slow_4px", 80, 32, 60, 64, 4, 0, 0, 0, false},
        {"fast_60px_left_to_right", 40, 32, 60, 64, 60, 0, 0, 0, false},
        {"fast_60px_right_to_left", 150, 32, 60, 64, -60, 0, 0, 0, false},
        {"oversteer_left_slide", 60, 32, 60, 64, 30, 0, 36, 0, false},
        {"oversteer_right_slide", 136, 32, 60, 64, -30, 0, -36, 0, false},
        {"spin_opposing_car_lr", 130, 32, 60, 64, -24, 0, 48, 0, false},
        {"diag_pass_moving_road", 50, 20, 60, 56, 40, 16, -10, 4, false},
        {"ui_mask_hud_over_car", 60, 32, 60, 64, 40, 0, 0, 0, true},
        {"thin_splitter_4px", 70, 50, 60, 4, 16, 4, -4, 0, false},
        {"leading_bumper_lr", 80, 32, 60, 64, 12, 0, -6, 0, false},
        {"leading_bumper_rl", 110, 32, 60, 64, -12, 0, 6, 0, false},
    };

    std::vector<uint8_t> bufC(static_cast<size_t>(kW) * kH * 4), bufUi(static_cast<size_t>(kW) * kH);
    std::vector<float> bufD(static_cast<size_t>(kW) * kH), bufM(static_cast<size_t>(kW) * kH * 2);

    bool allPassed = true;
    for (const Scene& sc : scenes) {
        const int nowX0 = sc.prevX0 + sc.dx, nowY0 = sc.prevY0 + sc.dy;
        const int midX0 = sc.prevX0 + sc.dx / 2, midY0 = sc.prevY0 + sc.dy / 2;
        constexpr int kHudX0 = 90, kHudX1 = 150, kHudY0 = 44, kHudY1 = 64;
        const auto in_hud = [&](int x, int y) {
            return sc.withHud && x >= kHudX0 && x < kHudX1 && y >= kHudY0 && y < kHudY1;
        };

        const auto upload_frame = [&](ID3D11Texture2D* texC, ID3D11Texture2D* texD, ID3D11Texture2D* texM, int cx0,
                                      int cy0) {
            for (unsigned y = 0; y < kH; ++y) {
                for (unsigned x = 0; x < kW; ++x) {
                    const size_t idx = static_cast<size_t>(y) * kW + x;
                    const bool hud = in_hud(static_cast<int>(x), static_cast<int>(y));
                    const bool inCar = static_cast<int>(x) >= cx0 && static_cast<int>(x) < cx0 + sc.carW &&
                                       static_cast<int>(y) >= cy0 && static_cast<int>(y) < cy0 + sc.carH;
                    if (hud) {
                        bufC[idx * 4 + 0] = 40, bufC[idx * 4 + 1] = 230, bufC[idx * 4 + 2] = 40, bufC[idx * 4 + 3] = 255;
                    } else if (inCar) {
                        bufC[idx * 4 + 0] = 230, bufC[idx * 4 + 1] = 30, bufC[idx * 4 + 2] = 20, bufC[idx * 4 + 3] = 255;
                    } else {
                        bufC[idx * 4 + 0] = 20, bufC[idx * 4 + 1] = 40, bufC[idx * 4 + 2] = 200, bufC[idx * 4 + 3] = 255;
                    }
                    bufD[idx] = inCar ? (0.1f / 10.0f) : (0.1f / 100.0f);
                    if (texM) {
                        bufM[idx * 2 + 0] = inCar ? -static_cast<float>(sc.dx) : -static_cast<float>(sc.roadDx);
                        bufM[idx * 2 + 1] = inCar ? -static_cast<float>(sc.dy) : -static_cast<float>(sc.roadDy);
                    }
                    bufUi[idx] = hud ? 0 : 255;  // uiIn = 1 - coverage (0 where HUD is drawn)
                }
            }
            context->UpdateSubresource(texC, 0, nullptr, bufC.data(), kW * 4, 0);
            context->UpdateSubresource(texD, 0, nullptr, bufD.data(), kW * 4, 0);
            if (texM)
                context->UpdateSubresource(texM, 0, nullptr, bufM.data(), kW * 8, 0);
            if (sc.withHud)
                context->UpdateSubresource(uiTex.Get(), 0, nullptr, bufUi.data(), kW, 0);
        };

        upload_frame(colorPrev.Get(), depthPrev.Get(), nullptr, sc.prevX0, sc.prevY0);
        upload_frame(colorNow.Get(), depthNow.Get(), motionNow.Get(), nowX0, nowY0);

        const WarpThresholds thr = warp_thresholds(90);
        WarpConstants c{};
        c.outTan[0] = -1, c.outTan[1] = 1, c.outTan[2] = 1, c.outTan[3] = -1;
        c.outerTan[0] = -1, c.outerTan[1] = 1, c.outerTan[2] = 1, c.outerTan[3] = -1;
        c.size[0] = kW, c.size[1] = kH, c.size[2] = kW, c.size[3] = kH;
        c.src[0] = 0, c.src[1] = 0, c.src[2] = kW, c.src[3] = kH;
        c.dst[0] = 0, c.dst[1] = 0, c.dst[2] = kW * 0.4f, c.dst[3] = 0.5f;
        c.dsz[0] = kW, c.dsz[1] = kH;
        c.thr[0] = thr.residualPx, c.thr[1] = thr.motionPx, c.thr[2] = thr.depthRatio, c.thr[3] = 1.0f;
        c.misc[0] = 1.0f, c.misc[1] = 1.0f, c.misc[3] = 0.0f;
        c.misc2[0] = 0.1f, c.misc2[1] = kWarpStill, c.misc2[2] = 1.0f;
        c.hist[0] = 1.0f, c.hist[1] = static_cast<float>(kDistW), c.hist[2] = static_cast<float>(kDistH);
        c.hrot0[0] = 1.0f, c.hrot1[1] = 1.0f, c.hrot2[2] = 1.0f;
        if (sc.withHud) {
            c.ui[0] = 1.0f;
            c.uiOuter[0] = 0.0f, c.uiOuter[1] = 0.0f, c.uiOuter[2] = 1.0f, c.uiOuter[3] = 1.0f;
        }

        context->VSSetShader(vs.Get(), nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->PSSetSamplers(0, 1, sampler.GetAddressOf());
        context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        context->UpdateSubresource(cb.Get(), 0, nullptr, &c, 0, 0);

        // Pass 1: dist_ps on depthPrev -> prevDistTex
        {
            const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kDistW), static_cast<float>(kDistH), 0, 1};
            context->RSSetViewports(1, &vp);
            context->OMSetRenderTargets(1, prevDistRtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* srvs[5] = {nullptr, nullptr, depthPrevSrv.Get(), nullptr, nullptr};
            context->PSSetShaderResources(0, 5, srvs);
            context->PSSetShader(distPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[5] = {};
            context->PSSetShaderResources(0, 5, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }
        // Pass 2: push_ps on motionNow + depthNow -> pushTex
        {
            const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
            context->RSSetViewports(1, &vp);
            context->OMSetRenderTargets(1, pushRtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* srvs[3] = {nullptr, motionNowSrv.Get(), depthNowSrv.Get()};
            context->PSSetShaderResources(0, 3, srvs);
            context->PSSetShader(pushPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[3] = {};
            context->PSSetShaderResources(0, 3, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }
        // Pass 3: interp_ps -> outTex
        {
            const D3D11_VIEWPORT vp{0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
            context->RSSetViewports(1, &vp);
            ID3D11UnorderedAccessView* uavs[1] = {countsUav.Get()};
            context->OMSetRenderTargetsAndUnorderedAccessViews(1, outRtv.GetAddressOf(), nullptr, 1, 1, uavs, nullptr);
            ID3D11ShaderResourceView* srvs[15] = {};
            srvs[0] = colorNowSrv.Get();
            srvs[1] = pushSrv.Get();
            srvs[2] = depthNowSrv.Get();
            srvs[6] = sc.withHud ? uiSrv.Get() : nullptr;
            srvs[13] = colorPrevSrv.Get();
            srvs[14] = prevDistSrv.Get();
            context->PSSetShaderResources(0, 15, srvs);
            context->PSSetShader(interpPs.Get(), nullptr, 0);
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[15] = {};
            context->PSSetShaderResources(0, 15, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }

        context->CopyResource(stagingOut.Get(), outTex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(stagingOut.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
            return false;

        int badCar = 0, totalCar = 0, badRoad = 0, totalRoad = 0, badHud = 0, totalHud = 0;
        const int margin = 2;
        const int marginY = sc.carH <= 6 ? 1 : margin;
        for (int y = 0; y < static_cast<int>(kH); ++y) {
            const uint8_t* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
            for (int x = 0; x < static_cast<int>(kW); ++x) {
                const int r = row[x * 4 + 0], g = row[x * 4 + 1], b = row[x * 4 + 2];
                const bool insideHud = sc.withHud && x >= kHudX0 + margin && x < kHudX1 - margin &&
                                       y >= kHudY0 + margin && y < kHudY1 - margin;
                const bool nearHud = sc.withHud && x >= kHudX0 - margin && x < kHudX1 + margin &&
                                     y >= kHudY0 - margin && y < kHudY1 + margin;
                const bool insideMidCar = x >= midX0 + margin && x < midX0 + sc.carW - margin &&
                                          y >= midY0 + marginY && y < midY0 + sc.carH - marginY;
                const bool outsideMidCar = x < midX0 - margin || x >= midX0 + sc.carW + margin ||
                                           y < midY0 - margin || y >= midY0 + sc.carH + margin;
                if (insideHud) {
                    ++totalHud;
                    if (g < 180 || r > 100 || b > 100)
                        ++badHud;
                } else if (!nearHud && insideMidCar) {
                    ++totalCar;
                    if (r < 180 || b > 80)
                        ++badCar;
                } else if (!nearHud && outsideMidCar) {
                    ++totalRoad;
                    if (b < 150 || r > 80)
                        ++badRoad;
                }
            }
        }
        context->Unmap(stagingOut.Get(), 0);
        const bool pass = badCar == 0 && badRoad == 0 && badHud == 0;
        std::printf("     d3d11 interp WARP [%s]: badCar=%d/%d badRoad=%d/%d badHud=%d/%d -> %s\n", sc.name, badCar,
                    totalCar, badRoad, totalRoad, badHud, totalHud, pass ? "PASS" : "FAIL");
        if (!pass)
            allPassed = false;
    }
    return allPassed;
}

}  // namespace simqvfr::layer
