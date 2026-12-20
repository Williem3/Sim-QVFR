// Assetto Corsa's mod: W0 (mod_w0.h). Built with the SDK alone: the game's calls come through the core's D3D11 hooks;
// what the observers don't hand over (a view's texture, the bound shaders, cbCamera) is asked of D3D11 itself, inside an
// observer, where our calls go straight to D3D11 and aren't observed.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "mod.hpp"
#include "mod_multi_view.hpp"

namespace acmod {

namespace {

constexpr uint64_t kSummaryEvery = 600;
constexpr uint64_t kVerdictAt = 600;            // scene frames of a session before its verdict line
constexpr uint64_t kSelfCheckAt[] = {300, 900};  // the process's scene frames the depth copy is checked at
constexpr uint32_t kSampledFrames = 3;          // the first scene frames of a session sampled for the twins' census
constexpr uint64_t kCameraGiveUp = 300;
constexpr uint32_t kPixelSlot = 9;              // the pixel twins' constant buffer (mod_main.cpp's kPixelRemapSlot)
constexpr size_t kCacheMax = 8192;
// The self-checks' compares: the post's depth copy (drawn by the MS-dims twin), the mid-scene one the soft particles read
// (eye 0's first eye-size R32F side pass reading the widened depth: the twin or the asked-size copy), and its negative
// control (that draw again into a texture of the mod's own, reading the widened depth as the game bound it).
constexpr const char* kPostTag = "ac W0 post depth copy (A the MSAA depth's sample 0 at the eye, B the game's copy)";
constexpr const char* kMidTag = "ac W0 mid-scene depth copy (A the MSAA depth's sample 0 at the eye, B the game's copy)";
constexpr const char* kNegativeTag = "ac W0 mid-scene negative control (A the MSAA depth's sample 0 at the eye, B the "
                                     "game's draw again without W0's change)";
constexpr uint32_t kSaidMax = 16;  // unseen readers and skipped views said per session
constexpr uint32_t kCopySaidMax = 32;  // distinct copy / resolve lines said per session
// ac_save's dust frames (the process's scene frames; the tester drives a donut in the sand from about 20 s in): eye 0's
// final, the mid-scene depth copy's output and W0's own read of the eye's depth, each saved (3 files a frame, 12 in all,
// besides the final at the ac_probe_at frames).
constexpr uint64_t kDustSaveAt[] = {1800, 2400, 3000, 3600};
// cbCamera's fields W0 reads (mod_probe_logic.h has the layout): its near and far planes, the screen size, the four
// floats at +304 (an alternate camera position and a threshold, the review's reading).
constexpr uint32_t kNearOffset = 208, kFarOffset = 212, kAltOffset = 304;

template <class T> void release(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

double ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

uint64_t count(const SqvfrHost* h, int32_t what) {
    return h && h->size >= offsetof(SqvfrHost, multi_view_shaders_count) + sizeof(void*) && h->multi_view_shaders_count
               ? h->multi_view_shaders_count(what)
               : 0;
}

// The self-check's shaders: a full-screen triangle; the multisampled depth's sample 0 at the pixel; a single-sampled
// R32F's texel at the pixel; each as grey in an RGBA16F target (compare_regions reads that).
constexpr char kCheckShaders[] = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
Texture2DMS<float> ms : register(t0);
float4 FromMs(float4 p : SV_Position) : SV_Target { float d = ms.Load(int2(p.xy), 0); return float4(d, d, d, 1); }
Texture2D<float> flat : register(t0);
float4 FromFlat(float4 p : SV_Position) : SV_Target { float d = flat.Load(int3(p.xy, 0)); return float4(d, d, d, 1); }
// For save_region (which tonemaps float colour x / (1 + x) before sRGB-encoding): x = v / (1 - v), so the PNG's linear
// grey is the raw value v itself (clamped to 0..0.9995: 0 black, 1 and past it white), then sRGB-encoded.
float4 Grey(float d) { float v = clamp(d, 0, 0.9995); float x = v / (1 - v); return float4(x, x, x, 1); }
float4 SaveMs(float4 p : SV_Position) : SV_Target { return Grey(ms.Load(int2(p.xy), 0)); }
float4 SaveFlat(float4 p : SV_Position) : SV_Target { return Grey(flat.Load(int3(p.xy, 0))); }
// The mid-scene check's grid: at the grid point's eye pixel q, A the depth's sample 0, S its sample 0 where a copy that
// maps its whole width onto the widened width reads for q (x' = (q.x + 0.5) * real / asked; `valid` when inside the
// eye's part), B the pass's output. k: eye W / grid W, eye H / grid H, real / asked, the eye's width.
cbuffer Grid : register(b0) { float4 k; };
Texture2D<float> flatB : register(t1);
float4 GridPoint(float4 p : SV_Position) : SV_Target {
    int2 q = int2(p.xy * k.xy);
    int eyeW = int(k.w);
    int sx = int((q.x + 0.5) * k.z);
    float valid = sx < eyeW ? 1 : 0;
    float a = ms.Load(q, 0);
    float s = ms.Load(int2(min(sx, eyeW - 1), q.y), 0);
    float b = flatB.Load(int3(q, 0));
    return float4(a, s, b, valid);
}
)";
constexpr uint32_t kGridMaxW = 512, kGridMaxH = 256;  // the grid's size (the eye's, at most this)
constexpr uint64_t kReadGiveUp = 300;                 // frames a read back is waited for
constexpr uint64_t kMidRetryFrames = 30;              // the mid-scene check tried again this many scene frames on
constexpr uint32_t kMidMaxRetries = 20;               // at most this many times a session

// A multisampled depth texture's shader-readable format (its depth plane).
DXGI_FORMAT depth_read_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool is_dust_frame(uint64_t n) {
    for (uint64_t at : kDustSaveAt)
        if (n == at)
            return true;
    return false;
}

bool compile(const char* entry, const char* profile, ID3DBlob** out) {
    ID3DBlob* errors = nullptr;
    const HRESULT hr = D3DCompile(kCheckShaders, sizeof(kCheckShaders) - 1, "ac_w0_check", nullptr, nullptr, entry, profile,
                                  0, 0, out, &errors);
    release(errors);
    return SUCCEEDED(hr) && *out;
}

// The largest dedicated video memory of the PC's hardware adapters (the headset's GPU is all but always the largest);
// 0 when DXGI can't say.
uint64_t largest_gpu_memory() {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory)
        return 0;
    uint64_t best = 0;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d = {};
        if (adapter && SUCCEEDED(adapter->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            best = std::max<uint64_t>(best, d.DedicatedVideoMemory);
        release(adapter);
    }
    factory->Release();
    return best;
}

}  // namespace

void W0::log(const std::string& line) const {
    if (host_ && host_->log)
        host_->log(SQVFR_LOG_INFO, ("ac mvr: " + line).c_str());
}

void W0::started(const LayoutScales& layout) {
    layout_ = layout;
    layoutKnown_ = layout.outer > 0;
    started_.store(true);
}

std::string W0::offered(uint32_t width, uint32_t height) {
    offeredW_.store(width);
    offeredH_.store(height);
    if (stock_.load()) {  // 0.9.5: the off test: nothing widened, the game as stock
        sqvfr::texture_widen(host_, nullptr);
        armed_.store(false);
        return printf_string("the off test: the eye-size textures made as the game asks (%ux%u), nothing widened (the "
                             "stock cost measured)",
                             width, height);
    }
    if (!settings_.widen) {
        sqvfr::texture_widen(host_, nullptr);
        armed_.store(false);
        return printf_string("ac_widen 0: the eye-size multisampled textures made as the game asks (%ux%u)", width, height);
    }
    room_ = room_for(width, height, layoutKnown_ ? layout_ : LayoutScales{}, settings_.roomPercent);
    std::string w3Line;
    if (w2Settings_.on && w3Settings_.on && layoutKnown_) {
        // W3: the room for the headset menu's largest focus view within the VRAM cap, once a process (the game makes its
        // targets once; a later session's rule must widen alike).
        if (!w3RoomSet_) {
            const uint64_t vram = largest_gpu_memory();
            const uint32_t cap = w3Settings_.roomCapMiB ? w3Settings_.roomCapMiB : w3_auto_cap_mib(vram);
            w3Room_ = w3_room(width, height, layout_, cap);
            w3RoomSet_ = true;
            w3Line = printf_string(
                "W3 room: %ux%u added beside the %ux%u eye (set by %s): the focus view up to %ux%u (the launch's %ux%u, the "
                "headset menu's largest %ux%u = 4x the native %.0fx%.0f); VRAM cap %.0f MiB (%s; the GPU's own memory %.0f "
                "MiB), the room ~%.0f MiB at %.0f bytes a pixel (W2's measured widened textures); a focus view taller "
                "than %u waits for the next race start",
                w3Room_.width, w3Room_.height, width, height, w3Room_.bound, w3Room_.maxFocusW, w3Room_.maxFocusH,
                w3Room_.launchW, w3Room_.launchH, w3Room_.menuMaxW, w3Room_.menuMaxH, w3Room_.nativeW, w3Room_.nativeH,
                w3Room_.capMiB,
                w3Settings_.roomCapMiB ? "ac_w3_room_mb" : "automatic: 1/32 of the GPU's memory, 256 to 1024 MiB",
                static_cast<double>(vram) / 1048576.0, w3Room_.costMiB, kW3BytesPerRoomPixel, w3Room_.maxFocusH);
        }
        room_.width = w3Room_.width;
        room_.height = w3Room_.height;
        if (!w3Line.empty())
            log(w3Line);
    }
    SqvfrTextureWidenRule rule = {sizeof(SqvfrTextureWidenRule)};
    rule.minSamples = 2;
    rule.width = width;
    rule.height = height;
    // Any bind flags (0xFFFFFFFF): CSP keeps a shader-read-only multisampled copy of the eye's depth (bind 0x8, refreshed
    // by CopyResource): left at the asked size, the copy from the widened depth is dropped by D3D11 and stays stale.
    rule.bindAny = settings_.anyBind ? 0xFFFFFFFFu : D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL;
    rule.extraWidth = room_.width;
    rule.extraHeight = room_.height;
    rule.reportAskedDesc = settings_.reportAsked ? 1 : 0;
    const bool ok = sqvfr::texture_widen(host_, &rule);
    armed_.store(ok);
    return printf_string("the eye-size multisampled textures (%ux%u, 2+ samples, %s) made %u wider "
                         "and %u taller (%ux%u: ac_room_percent %u%% of the eye, the focus view %ux%u at the launch's "
                         "layout needing %u beside it with the margin), GetDesc answering %s: %s",
                         width, height,
                         settings_.anyBind ? "any bind flags" : "render target or depth only (ac_widen_any_bind 0)",
                         room_.width, room_.height, width + room_.width, height + room_.height,
                         settings_.roomPercent, room_.focusW, room_.focusH, room_.neededW,
                         settings_.reportAsked ? "the asked size" : "the real size",
                         ok ? "armed" : "REFUSED by the core (its log says why): the session runs stock");
}

void W0::attach(ID3D11Device* device, ID3D11DeviceContext* context) {
    ++sessions_;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    sessionQpc_ = now.QuadPart;
    device_ = device;
    device_->AddRef();
    context_ = context;
    context_->AddRef();
    current_ = UINT64_MAX;
    stall_.reset();  // (0.9.16)
    if (stall_.on)
        log(printf_string(
            "ac stall: watch on (ac_stall_watch 1, session %u): the wall clock inside the mod's own heavier "
            "entry points (each frame's start and end work, the scene's end, the eyes' upscaler work, the "
            "cars' learning and bounds reads, the checks' read-backs), a line for any frame over %.0f ms "
            "from start to start (at most %u); not covered: the per-draw hooks and the core's own work",
            sessions_ + 1, kStallOverMs, kStallLines));
    boundKind_ = BindKind::None;
    boundRtv_ = boundResource_ = nullptr;
    sceneResource_ = depthResource_ = nullptr;
    sceneWide_ = depthWide_ = Widened();
    sceneSaid_ = false;
    widenedSaid_.clear();
    finalResource_ = nullptr;
    finalPending_ = false;
    swapped_ = false;
    copies_.set_device(device);
    unseenSaid_.clear();
    unseenShaders_.clear();
    unseenKinds_.clear();
    skippedSaid_.clear();
    check_ = Check::None;
    midDone_ = postDone_ = false;
    dustPending_ = midSave_ = false;
    copySaid_.clear();
    copyNotSaid_ = 0;
    sizeHint_.clear();
    fixSaid_.clear();
    stretchDraw_ = stretchMeasured_ = false;
    stretchDraws_ = stretchCopies_ = 0;
    candidates_.clear();  // each session learns its candidates again
    nextCandidate_ = 1;
    candidatesFullSaid_ = false;
    measureCandidate_ = -1;
    measuresThisFrame_ = 0;
    measureFrameCounted_ = UINT64_MAX;
    midWaiting_ = false;
    counts_ = sinceSummary_ = Counts();
    verdictSaid_ = false;
    cameraRead_ = false;
    summaryFrame_ = frame_.load();
    summaryTime_ = std::chrono::steady_clock::now();
    sampledLast_ = UINT64_MAX;
    psGeneration_ = vsGeneration_ = UINT64_MAX;
    midRetryAt_ = 0;
    midRetries_ = 0;
    midEye_ = -1;
    gaveUp_.store(false);
    gaveUpWhy_.clear();
    costC_ = CostCounts();
    costCpuMark_ = 0;
    costWallMark_ = 0;
    costWritten_ = 0;
    costEyeW_ = costEyeH_ = 0;
    costSeen_ = CostWindowSeen();
    quiet_ = quietSaid_ = false;
    costOwn_[0] = costOwn_[1] = costOwn_[2] = costOwn_[3] = 0;
    costSizeChanges_ = 0;
    gateSweep_ = GateSweep();
    w5EyeAloneAfter_ = 0;
    w5EyeAloneFrame_ = UINT64_MAX;
    offTestDue_.store(false);
    mask_session_start();
    fg_session_start();
    fgen_session_start();
    up_session_start();  // (0.9.11: after frame generation's: it shares its depth copy and cbCamera copies)
    cars_session_start();
    look_session_start();  // (0.9.13: ac_look_probe)
    fence_session_start();  // (0.9.17: ac_qvfr_ab, stock launches too)
    resolve_session_start();  // (0.9.18: ac_resolve_watch, the cycle's j and k; after the fence's cycle is known)
    jitter_session_start();
    w1_session_start();
    w2_session_start();
    player_session_start();  // (0.9.22: what this session runs of the player's features, and why)
    if (stock_.load())
        log(printf_string("stock cost (session %u): the off test ([experiment] qvfr_off_test): QVFR refused at the start, "
                          "the game drawn as stock at %ux%u; W0 only times its eyes' scene parts and its render thread "
                          "(the cost's stock numbers, written to %s in the log's folder)",
                          sessions_, offeredW_.load(), offeredH_.load(), kStockFile));
}

void W0::clear_ps_cache() {
    for (auto& [ps, info] : psInfo_) {
        release(info.twin);
        release(info.scaleTwin);
        release(info.posTwin);
    }
    psInfo_.clear();
    psLast_.forget();
    uiShaders_.clear();  // (0.9.11: the HUD shaders by address: a new shader may sit at one now)
}

void W0::clear_vs_cache() {
    for (auto& [vs, info] : vsInfo_) {
        release(info.nvTwin);
        release(info.instTwin);
    }
    vsInfo_.clear();
    vsLast_.forget();
}

void W0::release_caches() {
    clear_ps_cache();
    clear_vs_cache();
}

void W0::detach() {
    if (!device_)
        return;
    if (counts_.sceneFrames && !stock_.load())
        settings_.checks ? summary() : log(health() + " [at the session's end]");
    if (stall_.on) log(stall_.session_line(sessions_));  // (0.9.16)
    look_session_end();  // (0.9.13: the look probe's summary and gate lines, stock launches too)
    fence_session_end();  // (0.9.17: the fence measure's last read-backs and its lines, stock launches too)
    resolve_session_end();  // (0.9.18: the watch's session lines, stock launches too)
    player_surface();       // (0.9.22: a session shorter than the verdict's frames says it here)
    gate_lines();  // (0.9.5: before W5's tally goes with W1's end)
    cost_release();
    mask_session_end();
    fg_session_end();
    up_session_end();  // (before frame generation's: its textures are let go there)
    fgen_session_end();
    cars_session_end();
    jitter_session_end();
    w1_session_end();  // (no D3D11 call: detach may run off the render thread)
    w2_session_end();
    release_caches();
    release(prevPs_);
    for (uint32_t i = 0; i < prevInstanceCount_ && i < 16; ++i)
        release(prevInstances_[i]);
    prevInstanceCount_ = 0;
    release(prevCb_);
    release(swapDepthSrv_);
    release(checkSrv_);
    check_ = Check::None;
    for (UnseenSwap& s : unseenSwaps_) {
        release(s.game);
        release(s.copy);
    }
    unseenSwaps_.clear();
    copies_.release();
    release(scratchRtv_);
    release(scratch_);
    release(dimsCb_);
    dimsUploaded_.clear();
    release(scaleCb_);
    scaleUploaded_.clear();
    scaleDraw_ = false;
    for (CameraRead& r : cameraReads_)
        release(r.staging);
    cameraReads_.clear();
    for (CbDump& d : dumps_)
        for (auto& stage : d.staging)
            for (ID3D11Buffer*& b : stage)
                release(b);
    dumps_.clear();
    release_measures();
    for (GridRead& g : grids_)
        release(g.staging);
    grids_.clear();
    release(gridRtv_);
    release(gridTex_);
    release(gridCb_);
    release(gridPs_);
    gridTried_ = false;
    release(checkArtv_);
    release(checkBrtv_);
    release(checkA_);
    release(checkB_);
    release(checkVs_);
    release(checkMs_);
    release(checkFlat_);
    release(saveMs_);
    release(saveFlat_);
    release(depthSrv_);
    depthViewOf_ = nullptr;
    depthSrvTried_ = false;
    release(deferred_);
    checkTried_ = false;
    release(context_);
    release(device_);
    log(printf_string("session %u ended: W0's objects let go (the asked-size copies too)", sessions_));
}

void W0::frame_end() { frame_.fetch_add(1, std::memory_order_acq_rel); }

void W0::fault(const char* where) {
    // The game's state as the game set it, whatever W1 had bound for the draw in flight, NVIDIA's two views off.
    try {
        if (context_ && w1Draw_)
            w1_after(context_);
        if (context_)
            w1_views_off(context_);
    } catch (...) {
    }
    if (!faultSaid_) {
        faultSaid_ = true;
        log(printf_string("an exception in the %s observer: W0's observing stops (the game's picture is its own)", where));
    }
    off_.store(true);
}

// ---- The render thread ----

Target W0::describe(void* view, bool depth) const {
    Target t;
    if (!view)
        return t;
    ID3D11Resource* resource = nullptr;
    static_cast<ID3D11View*>(view)->GetResource(&resource);
    uint32_t mip = 0;
    if (depth) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
        static_cast<ID3D11DepthStencilView*>(view)->GetDesc(&d);
        t.format = d.Format;
        if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D)
            mip = d.Texture2D.MipSlice;
    } else {
        D3D11_RENDER_TARGET_VIEW_DESC d = {};
        static_cast<ID3D11RenderTargetView*>(view)->GetDesc(&d);
        t.format = d.Format;
        if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D)
            mip = d.Texture2D.MipSlice;
    }
    if (resource) {
        t.resource = resource;  // compared only (the view keeps it alive while bound)
        ID3D11Texture2D* texture = nullptr;
        if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture))) && texture) {
            D3D11_TEXTURE2D_DESC d = {};
            texture->GetDesc(&d);  // a widened texture's asked size (ac_widen_report_asked): the eye's
            t.width = std::max(1u, d.Width >> std::min(mip, 31u));
            t.height = std::max(1u, d.Height >> std::min(mip, 31u));
            t.samples = d.SampleDesc.Count;
            texture->Release();
        }
        resource->Release();
    }
    return t;
}

// Whether a resource was widened (SqvfrHost::texture_widened: its private data, asked each time: a game target made
// again may sit at the address of one before).
W0::Widened W0::widened_of(void* resource) {
    if (!resource)
        return {};
    Widened w;
    w.known = true;
    SqvfrTextureWidened t;
    if (sqvfr::texture_widened(host_, resource, t)) {
        w.widened = true;
        w.askedW = t.askedWidth;
        w.askedH = t.askedHeight;
        w.w = t.width;
        w.h = t.height;
        w.format = t.format;
        w.samples = t.samples;
    }
    return w;
}

void W0::sync(void* context) { tick(static_cast<ID3D11DeviceContext*>(context)); }

void W0::tick(ID3D11DeviceContext* context) {
    renderThread_.store(GetCurrentThreadId(), std::memory_order_relaxed);
    const uint64_t frame = frame_.load(std::memory_order_acquire);
    if (frame == current_)
        return;
    if (current_ != UINT64_MAX) {
        const StallScope ss(stall_, "the frame's end (finish_frame, look_eye_end)");
        look_eye_end(context, 1);  // (0.9.13: the second eye's post is over at the frame's end)
        resolve_eye_end(context, 1);  // (0.9.18)
        finish_frame();
    }
    if (stall_.on) {  // (0.9.16: the frame before's own sections, when it stalled)
        const std::string line = stall_.frame_start(counts_.sceneFrames + 1, stall_now_ms());
        if (!line.empty()) log(line);
    }
    begin_frame(frame, context);
}

void W0::begin_frame(uint64_t frame, ID3D11DeviceContext* context) {
    w1_views_off(context);  // (before anything of W0's or the core's reaches the GPU)
    current_ = frame;
    tracker_.set_size(offeredW_.load(), offeredH_.load());
    tracker_.begin_frame();
    finalResource_ = nullptr;
    finalPending_ = false;
    // 0.9.5: the quiet window (ac_cost_window): nothing of the checks' in this frame.
    quiet_ = costWindow_.contains(counts_.sceneFrames + 1);
    if (quiet_ && !quietSaid_) {
        quietSaid_ = true;
        log(printf_string("cost: the quiet window opens at scene frame %llu for %llu frames (session %u): no compares, "
                          "read-backs, A/B switch, refusal or probe work; the cost line's numbers from it alone",
                          static_cast<unsigned long long>(costWindow_.first),
                          static_cast<unsigned long long>(costWindow_.frames), sessions_));
    }
    costOwnMark_[0] = counts_.checkMs;
    costOwnMark_[1] = w1c_.cpuMs;
    costOwnMark_[2] = w2c_.cpuMs;
    costOwnMark_[3] = w4c_.cpuMs;
    costSizeMark_ = w3c_.sizeChanges;
    if (!quiet_) {
        const StallScope ss(stall_, "the checks' compares and read-backs (compare_regions_poll, collect_results)");
        sqvfr::compare_regions_poll(host_, context);
        collect_results(context);
    }
    // (0.9.16: each frame-start step its own section of the stall watch)
    {
        const StallScope ss(stall_, "w1_frame_begin");
        w1_frame_begin(context);
    }
    {
        const StallScope ss(stall_, "up_frame_begin (the upscaler's state, the measure's read-backs)");
        up_frame_begin(context);
    }
    {
        const StallScope ss(stall_, "w2_frame_begin");
        w2_frame_begin(context);
    }
    {
        const StallScope ss(stall_, "cost_begin_frame (the cost window)");
        cost_begin_frame(context);
    }
    {
        const StallScope ss(stall_, "mask_collect");
        mask_collect(context);
    }
    {
        const StallScope ss(stall_, "fg_frame_begin");
        fg_frame_begin(context);
    }
    {
        const StallScope ss(stall_, "fgen_frame_begin (frame generation's inputs)");
        fgen_frame_begin(context);
    }
    {
        const StallScope ss(stall_, "cars_frame_begin (learning, census, the bounds reader)");
        cars_frame_begin(context);
    }
    player_frame_begin(context);  // (0.9.22: the scene's sample count, the verdict, the surface gate)
    {
        const StallScope ss(stall_, "look_frame_begin");
        look_frame_begin(context);
    }
    {
        const StallScope ss(stall_, "jitter_frame_begin");
        jitter_frame_begin(context);
    }
    {
        const StallScope ss(stall_, "fence_frame_begin (the fence cycle's phase, the measure's read-backs)");
        fence_frame_begin(context);
    }
    if (resolveOn_) {
        const StallScope ss(stall_, "resolve_frame_begin (the resolve watch's read-backs and lines)");
        resolve_frame_begin(context);
    }
    // The core marks the shaders it sees: an unmarked one was made before it saw the device (an unseen reader's test).
    marksSeen_ = count(host_, SQVFR_MVS_COUNT_SHADERS_MARKED_SEEN) > 0;
    // Each frame redraws the eyes: every copy stale (and the GPU timings that came back taken).
    copies_.all_written();
    copies_.poll(context);
    if (!cameraReads_.empty() && !quiet_)
        read_cameras(context);
    if (!dumps_.empty())
        read_dumps(context);
    if (!grids_.empty())
        read_grids(context);
    if (!measures_.empty())
        read_measures(context);
    if (frame && frame % kSummaryEvery == 0 && !quiet_)
        settings_.checks ? summary() : log(health());  // (0.9.0: the summaries only with ac_checks)
    resolve_fix_frame_begin();                         // (0.9.19: the fix's line so far with W0's summary)
    // The service's shaders made since the caches were filled: an address may hold a new shader now.
    const uint64_t psGen = count(host_, SQVFR_MVS_COUNT_PIXEL_SHADER_GENERATION),
                   vsGen = count(host_, SQVFR_MVS_COUNT_SHADER_GENERATION);
    if (psGen != psGeneration_) {
        clear_ps_cache();
        psGeneration_ = psGen;
    }
    if (vsGen != vsGeneration_) {
        clear_vs_cache();
        vsGeneration_ = vsGen;
    }
}

void W0::finish_frame() {
    tracker_.end_frame();
    if (dustPending_) {
        dustPending_ = false;
        if (!midDone_)
            log(printf_string("ac_save (scene frame %llu): no mid-scene depth copy seen in either eye (a side pass in "
                              "an eye's scene part drawing a full-screen draw into an eye-size R32_FLOAT x1 target): its "
                              "output and the eye's depth not saved",
                              static_cast<unsigned long long>(sceneFramesTotal_ + 1)));
    }
    if (selfCheckPending_) {  // a check frame: a check whose pass wasn't seen is said
        selfCheckPending_ = false;
        const auto u = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
        if (!midDone_) {
            log(printf_string("self-check (scene frame %llu): no mid-scene depth copy seen in either eye (a side pass "
                              "in an eye's scene part drawing a full-screen draw into an eye-size R32_FLOAT x1 target): not "
                              "compared%s",
                              u, midResult_ == 0 && midRetries_ < kMidMaxRetries ? "; tried again later" : ""));
            mid_retry();
        }
        if (!postDone_)
            log(printf_string("self-check (scene frame %llu): no post depth copy seen in eye 0 (an eye-size R32_FLOAT x1 "
                              "post pass drawn by an MS-dims twin): not compared",
                              u));
    }
    const FrameResult& r = tracker_.last();
    if (!r.hadSpan) {
        ++counts_.framesNoEyes;
        return;
    }
    ++counts_.sceneFrames;
    ++sinceSummary_.sceneFrames;
    ++sceneFramesTotal_;
    cost_frame();
    give_up_check();
    if (tracker_.shape_changes() != shapeChangesSaid_ && shapeChangesSaid_ < 8) {
        shapeChangesSaid_ = tracker_.shape_changes();
        log(printf_string("shape: %s (frame %llu)", tracker_.shape_text().c_str(), static_cast<unsigned long long>(current_)));
    }
    if (counts_.sceneFrames == kVerdictAt && !verdictSaid_ && !settings_.checks) {
        verdictSaid_ = true;
        log(health());  // (0.9.0: a player's launch: the health line, no verdicts)
    }
    if (counts_.sceneFrames == kVerdictAt && !verdictSaid_) {
        verdictSaid_ = true;
        bool pass = false;
        const std::string line = w0_verdict(tally(), pass);
        log(line);
        if (w1Settings_.on && !w1VerdictSaid_ && !w2Settings_.on) {  // (with W2 on, its verdict says W1's part)
            w1VerdictSaid_ = true;
            bool w1Pass = false;
            log(w1_verdict(w1_tally(), w1Pass));
        }
        w2_verdict_now();
    }
}

W0Tally W0::tally() const {
    W0Tally t;
    t.texturesWidened = count(host_, SQVFR_MVS_COUNT_TEXTURES_WIDENED);
    t.extraBytes = count(host_, SQVFR_MVS_COUNT_WIDENED_EXTRA_BYTES);
    t.sceneWidened = sceneWide_.widened;
    t.depthWidened = depthWide_.widened;
    t.sceneFrames = counts_.sceneFrames;
    t.sceneViewports = counts_.sceneViewports;
    t.sceneViewportsOther = counts_.sceneViewportsOther;
    t.dimsDraws = counts_.dimsDraws;
    t.unhandled = counts_.unhandled;
    t.sceneDraws = counts_.sceneDraws;
    t.sceneDrawsVsTwin = counts_.sceneDrawsVsTwin;
    t.resolvesWidened = counts_.resolvesWidened;
    t.copiesThrough = counts_.gameCopiesThrough + counts_.gameCopiesStockFail;
    t.copiesReplaced = counts_.gameCopiesReplaced;
    t.copiesFailed = counts_.gameCopiesFailed;
    t.cameraRead = cameraRead_;
    t.cameraScreen[0] = cameraScreen_[0];
    t.cameraScreen[1] = cameraScreen_[1];
    t.offeredW = offeredW_.load();
    t.offeredH = offeredH_.load();
    t.unseenReaders = unseenShaders_.size();
    t.copies = counts_.copies;
    t.copiesSkipped = counts_.copiesSkipped;
    t.notCopied = counts_.notCopied;
    t.postCheck = postResult_;
    t.midCheck = midResult_;
    t.negativeCheck = negResult_;
    for (const Candidate& c : candidates_) {
        switch (c.state) {
            case StretchState::Fine: ++t.stretchFine; break;
            case StretchState::Verified: ++t.stretchVerified; break;
            case StretchState::Reverted: ++t.stretchReverted; break;
            case StretchState::RescaleVerified: ++t.stretchRescaled; break;
            case StretchState::NotRead: ++t.stretchNotRead; break;
            default: ++t.stretchUndecided; break;
        }
    }
    return t;
}

// ---- 0.9.0: a player's launch (mod_release_logic.h) ----

void W0::give_up_check() {
    if (gaveUp_.load() || !w2Settings_.on)
        return;
    // 0.9.5: [experiment] qvfr_off_test=N's time came (the mod asks it once a frame): a give-up as any other.
    if (offTestDue_.load()) {
        gaveUpWhy_ = "forced by [experiment] qvfr_off_test";
        gaveUp_.store(true);
        w1_views_off(context_);
        log(printf_string("QVFR given up for session %u: %s; the game's eyes shown as it drew them (at the periphery's "
                          "size) until the next race start",
                          sessions_, gaveUpWhy_.c_str()));
        sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_RENDERING, ("ac: " + gaveUpWhy_).c_str());
        return;
    }
    const std::string why = ac_give_up(true, sceneSaid_, sceneWide_.widened, depthWide_.widened, counts_.sceneFrames,
                                       w2c_.composed, w2Refused_.empty() ? std::string() : w2Refused_.front());
    if (why.empty())
        return;
    gaveUpWhy_ = why;
    gaveUp_.store(true);
    w1_views_off(context_);
    log(printf_string("QVFR given up for session %u: %s; the game's eyes shown as it drew them (at the periphery's size) "
                      "until the next race start",
                      sessions_, why.c_str()));
    sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_RENDERING, ("ac: " + why).c_str());
}

std::string W0::health() const {
    AcHealth h;
    h.session = sessions_;
    h.frame = current_ == UINT64_MAX ? 0 : current_;
    h.sceneFrames = counts_.sceneFrames;
    h.sceneWidened = sceneWide_.widened;
    h.depthWidened = depthWide_.widened;
    h.widenedMiB = static_cast<double>(count(host_, SQVFR_MVS_COUNT_WIDENED_EXTRA_BYTES)) / 1048576.0;
    if (w1Settings_.on) {
        const W1Tally w1 = w1_tally();
        h.backend = !w1Widened_ && !w1c_.sceneDraws ? "none yet" : w1Nvidia_ ? "NVIDIA's multi-view rendering" : "instancing";
        h.backendWhy = w5Settings_.on ? w5Why_ : std::string();
        h.fellBack = w1FellBack_;
        h.sceneDraws = w1.sceneDraws;
        h.doubled = w1.doubled;
        if (w5Settings_.on) {
            h.sceneDraws = h.doubled = 0;
            for (const W5Backend& b : w5b_) {
                h.sceneDraws += b.sceneDraws;
                h.doubled += b.doubled;
                h.redrawn += b.redrawn;
                h.eyeAlone += b.eyeAlone;
            }
        } else {
            h.eyeAlone = w1.sceneDraws - std::min(w1.sceneDraws, w1.doubled);
        }
    } else {
        h.backend = "off (ac_w1 0)";
    }
    if (w2Settings_.on) {
        const W2Tally w2 = w2_tally();
        h.composed = w2.composed;
        h.notComposed = w2.notComposed;
        h.firstRefusal = w2Refused_.empty() ? std::string() : w2Refused_.front();
        h.focusW = w2.focusW;
        h.focusH = w2.focusH;
        h.roomW = w3Settings_.on ? w3Room_.width : room_.width;
        h.roomBound = w3Settings_.on ? w3Room_.bound : "the launch's focus view";
        h.clamps = w3c_.clamps;
        if (w4Settings_.on) {
            const W4Tally w4 = w4_tally();
            h.views = w4.views;
            h.replayed = w4.replayed;
            h.transfer = w4.fellBack;
            h.transferWhy = w4.reasons.text();
        }
        h.boxAgeMs = w3Latency_.timed ? w3Latency_.boxAgeMs / static_cast<double>(w3Latency_.timed) : 0;
    }
    h.unhandled = counts_.unhandled;
    h.copiesDropped = counts_.gameCopiesFailed;
    h.gaveUp = gaveUpWhy_;
    return ac_health_text(h);
}

std::string W0::device_note() const {
    const uint64_t kind = count(host_, SQVFR_MVS_COUNT_SESSION_DEVICE);
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    const char* how = kind == SQVFR_MVS_DEVICE_ADOPTED            ? "adopted"
                      : kind == SQVFR_MVS_DEVICE_HOOKED_AT_CREATION ? "hooked at creation"
                      : kind == SQVFR_MVS_DEVICE_HOOKED_LATE        ? "hooked late (at its session)"
                                                                    : nullptr;
    const uint64_t adoption = count(host_, SQVFR_MVS_COUNT_ADOPTION);
    const uint64_t patched = count(host_, SQVFR_MVS_COUNT_ADOPTION_PATCHED_ENTRIES);
    const std::string hooks = adoption == 1   ? printf_string("adoption hooks in%s", patched ? printf_string(
                                                    " (%llu of d3d11's entries overwritten by another hooker: its own "
                                                    "functions hooked)", u(patched)).c_str() : "")
                              : adoption == 2 ? std::string("adoption REFUSED (the core's log says which function and module)")
                                              : std::string("adoption not asked");
    if (!how)
        return "device: not known to the multi-view service (an older core, or not hooked); " + hooks;
    std::string when;
    const int64_t at = static_cast<int64_t>(count(host_, SQVFR_MVS_COUNT_SESSION_DEVICE_QPC));
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    if (at && sessionQpc_ && freq.QuadPart)
        when = printf_string(" %.3f s %s the session's start", std::abs(static_cast<double>(sessionQpc_ - at)) / freq.QuadPart,
                             at <= sessionQpc_ ? "before" : "after");
    return printf_string("device: %s%s, seen since: VS %llu / PS %llu / layouts %llu, textures %llu%s; %s", how, when.c_str(),
                         u(count(host_, SQVFR_MVS_COUNT_SESSION_VERTEX_SHADERS)),
                         u(count(host_, SQVFR_MVS_COUNT_SESSION_PIXEL_SHADERS)),
                         u(count(host_, SQVFR_MVS_COUNT_SESSION_INPUT_LAYOUTS)),
                         u(count(host_, SQVFR_MVS_COUNT_SESSION_TEXTURES)),
                         kind == SQVFR_MVS_DEVICE_HOOKED_AT_CREATION ? "" : " (those made before: not known)",
                         hooks.c_str());
}

std::string W0::not_widened_note() const {
    if (!settings_.widen || !armed_.load() || count(host_, SQVFR_MVS_COUNT_SESSION_DEVICE) != SQVFR_MVS_DEVICE_ADOPTED)
        return "";
    const int64_t adopted = static_cast<int64_t>(count(host_, SQVFR_MVS_COUNT_SESSION_DEVICE_QPC));
    const int64_t match = static_cast<int64_t>(count(host_, SQVFR_MVS_COUNT_FIRST_WIDEN_MATCH_QPC));
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const auto ago = [&](int64_t t) {
        return printf_string("%.3f s before the session's start", static_cast<double>(sessionQpc_ - t) / freq.QuadPart);
    };
    if (!match)
        return printf_string("; the device was adopted %s, and no eye-size multisampled creation (the rule's) was seen on "
                             "it since: its eye targets were made before its adoption (before the first call of the "
                             "game's own code the hooks saw), or before the rule was armed",
                             ago(adopted).c_str());
    return printf_string("; the device was adopted %s, the rule's first eye-size multisampled creation seen %s%s",
                         ago(adopted).c_str(), ago(match).c_str(),
                         match < adopted ? " (on another device, before the adoption)"
                                         : ": these targets aren't the ones seen (made before the adoption, or again "
                                           "since with another size)");
}

void W0::summary() {
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - summaryTime_).count();
    const uint64_t frames = current_ != UINT64_MAX && current_ >= summaryFrame_ ? current_ - summaryFrame_ : 0;
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    const Counts& s = sinceSummary_;
    log(printf_string("summary frame %llu (session %u): %.1f fps over %llu frames (%llu with the eyes drawn); offered %ux%u; "
                      "widened: %llu textures, +%.1f MB (the process's); the scene target %s, the depth %s; eye-scene "
                      "viewports %llu, not 0,0 WxH %llu%s%s; ResolveSubresource on a widened texture %llu; the game's "
                      "copies and resolves on a widened texture %llu (%.2f a frame): %llu through with matching sizes, "
                      "%llu through as D3D11 refuses them at any size, %llu replaced by W0's, %llu DROPPED; between "
                      "eye-size multisampled textures not widened %llu; the copy observer's own time %.3f ms a frame; "
                      "dims twin on %llu draws (%.2f a frame%s%s); draws reading a widened texture's size "
                      "without a twin %llu; the draw observer's own time %.3f ms a frame",
                      u(current_), sessions_, seconds > 0 ? frames / seconds : 0.0, u(frames), u(s.sceneFrames),
                      offeredW_.load(), offeredH_.load(), u(count(host_, SQVFR_MVS_COUNT_TEXTURES_WIDENED)),
                      count(host_, SQVFR_MVS_COUNT_WIDENED_EXTRA_BYTES) / (1024.0 * 1024.0),
                      sceneWide_.widened ? printf_string("%ux%u -> %ux%u", sceneWide_.askedW, sceneWide_.askedH,
                                                         sceneWide_.w, sceneWide_.h).c_str()
                                         : "NOT widened",
                      depthWide_.widened ? printf_string("%ux%u -> %ux%u", depthWide_.askedW, depthWide_.askedH,
                                                         depthWide_.w, depthWide_.h).c_str()
                                         : "NOT widened",
                      u(s.sceneViewports), u(s.sceneViewportsOther), s.lastOtherViewport.empty() ? "" : " (the last: ",
                      s.lastOtherViewport.empty() ? "" : (s.lastOtherViewport + ")").c_str(), u(s.resolvesWidened),
                      u(s.gameCopies), s.sceneFrames ? static_cast<double>(s.gameCopies) / s.sceneFrames : 0.0,
                      u(s.gameCopiesThrough), u(s.gameCopiesStockFail), u(s.gameCopiesReplaced), u(s.gameCopiesFailed),
                      u(s.gameCopiesUnwidened), frames ? s.gameCopyMs / frames : 0.0, u(s.dimsDraws),
                      s.sceneFrames ? static_cast<double>(s.dimsDraws) / s.sceneFrames : 0.0,
                      s.dimsPasses.empty() ? "" : "; in ", s.dimsPasses.c_str(), u(s.unhandled),
                      frames ? s.checkMs / frames : 0.0));
    const int32_t backend = host_ && host_->size >= offsetof(SqvfrHost, multi_view_shaders_backend) + sizeof(void*) &&
                                    host_->multi_view_shaders_backend
                                ? host_->multi_view_shaders_backend()
                                : SQVFR_MVS_BACKEND_NONE;
    log(printf_string("summary frame %llu: %s; scene draws in the sampled frames %llu: %.1f%% with the %s vertex twin, "
                      "%.1f%% with a pixel-position twin (shaders reading SV_Position); MS-dims shaders made %llu, twinned "
                      "%llu; cbCamera: %s",
                      u(current_), device_note().c_str(), u(s.sceneDraws),
                      s.sceneDraws ? 100.0 * s.sceneDrawsVsTwin / s.sceneDraws : 0.0,
                      backend == SQVFR_MVS_BACKEND_INSTANCED ? "instanced" : "NVIDIA",
                      s.sceneDraws ? 100.0 * s.sceneDrawsPsTwin / s.sceneDraws : 0.0,
                      u(count(host_, SQVFR_MVS_COUNT_MS_DIMS_SHADERS)), u(count(host_, SQVFR_MVS_COUNT_MS_DIMS_TWINS)),
                      cameraRead_ ? printf_string("screen (+224) %gx%g (%s the offered %ux%u), near/far (+208/+212) %g / "
                                                  "%g, +304..+316 %g %g %g %g",
                                                  cameraScreen_[0], cameraScreen_[1],
                                                  cameraScreen_[0] == static_cast<float>(offeredW_.load()) &&
                                                          cameraScreen_[1] == static_cast<float>(offeredH_.load())
                                                      ? "="
                                                      : "NOT",
                                                  offeredW_.load(), offeredH_.load(), cameraNearFar_[0], cameraNearFar_[1],
                                                  cameraAlt_[0], cameraAlt_[1], cameraAlt_[2], cameraAlt_[3])
                                        .c_str()
                                  : "not read yet"));
    const auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; };
    const uint64_t noPositionTwin = s.sceneDraws - std::min(s.sceneDraws, s.sceneDrawsPsTwin);
    log(printf_string("summary frame %llu: unseen readers (pixel shaders made before the multi-view service saw the device, "
                      "reading a widened multisampled texture): %zu distinct this session%s%s; %llu draws; asked-size "
                      "copies %llu made (%.2f a frame), %llu reused, %llu skipped, %llu left as they are (ac_unseen_copy "
                      "%d); the copy's GPU time %s, its CPU time %.3f ms a frame; scene draws in the sampled frames with a "
                      "shader the service never saw: pixel %.1f%%, vertex %.1f%%; without a pixel-position twin %.1f%% "
                      "(%.1f%% unseen shaders, %.1f%% seen ones that don't read SV_Position or were refused)",
                      u(current_), unseenShaders_.size(), unseenKinds_.empty() ? "" : ": ", unseenKinds_.c_str(),
                      u(s.unseenDraws), u(s.copies), s.sceneFrames ? static_cast<double>(s.copies) / s.sceneFrames : 0.0,
                      u(s.copiesReused), u(s.copiesSkipped), u(s.notCopied), settings_.unseenCopy ? 1 : 0,
                      copies_.gpu_timings()
                          ? printf_string("%s depth, %s colour a copy (the last of %llu sampled)",
                                          copies_.last_gpu_ms(true) >= 0
                                              ? printf_string("%.3f ms", copies_.last_gpu_ms(true)).c_str() : "-",
                                          copies_.last_gpu_ms(false) >= 0
                                              ? printf_string("%.3f ms", copies_.last_gpu_ms(false)).c_str() : "-",
                                          u(copies_.gpu_timings())).c_str()
                          : "not sampled yet",
                      frames ? s.copyIssueMs / frames : 0.0, pct(s.sceneDrawsPsUnseen, s.sceneDraws),
                      pct(s.sceneDrawsVsUnseen, s.sceneDraws), pct(noPositionTwin, s.sceneDraws),
                      pct(s.sceneDrawsPsUnseen, s.sceneDraws),
                      pct(noPositionTwin - std::min(noPositionTwin, s.sceneDrawsPsUnseen), s.sceneDraws)));
    const uint64_t hook = count(host_, SQVFR_MVS_COUNT_GETDESC_FUNCTION_HOOK),
                   past = count(host_, SQVFR_MVS_COUNT_GETDESC_PAST_VTABLE);
    unsigned real = 0, asked = 0, neither = 0, unread = 0;
    for (const auto& [ps, h] : sizeHint_)
        (h == SizeHint::Real ? real : h == SizeHint::Asked ? asked : h == SizeHint::None ? neither : unread) += 1;
    log(printf_string("summary frame %llu: GetDesc on widened textures: d3d11's function %s; %llu calls through the "
                      "texture's own vtable entry, %llu past it%s; the mid-scene depth copy fix (ac_depth_copy_fix %d): "
                      "%llu draws read W0's stretched copy (%llu copies made); shaders of its shape fed the real width %u, "
                      "the asked width %u, neither %u, not read yet %u",
                      u(current_),
                      hook == 1   ? "hooked (reportAskedDesc at the function level)"
                      : hook == 2 ? "NOT hooked (refused: the core's log says why)"
                                  : "not hooked (no widened creation with reportAskedDesc yet, or an older core)",
                      u(count(host_, SQVFR_MVS_COUNT_GETDESC_THROUGH_VTABLE)), u(past),
                      past ? " (the core's \"reached d3d11's function past\" lines name the callers)"
                           : " (none: GetDesc is not how the real size leaks)",
                      settings_.depthCopyFix ? 1 : 0, u(stretchDraws_), u(stretchCopies_), real, asked, neither, unread));
    if (settings_.depthCopyFix && settings_.stretchMeasure) {
        unsigned fine = 0, stretched = 0, verifying = 0, undecided = 0, reverted = 0, rescaled = 0, rescaling = 0,
                 notRead = 0;
        for (const Candidate& c : candidates_)
            (c.state == StretchState::Fine              ? fine
             : c.state == StretchState::Verified        ? stretched
             : c.state == StretchState::Stretched       ? verifying
             : c.state == StretchState::Reverted        ? reverted
             : c.state == StretchState::RescaleVerified ? rescaled
             : c.state == StretchState::Rescaled        ? rescaling
             : c.state == StretchState::NotRead         ? notRead
                                                        : undecided) += 1;
        const double perFrame = s.sceneFrames ? 1.0 / static_cast<double>(s.sceneFrames) : 0.0;
        log(printf_string("summary frame %llu: stretch candidates (ac_stretch_measure 1, session %u): %zu: %u judged fine, %u "
                          "stretched and verified, %u stretched and verifying, %u undecided, %u reverted; %u not read, %u "
                          "rescaled by their sample-scale twin and verified, %u rescaled and verifying, twin draws %.2f a "
                          "frame (ac_sample_scale %d); stretched "
                          "draws %.2f a frame, stretched copies %.2f made / %.2f reused a frame, their CPU time %.3f ms a "
                          "frame, the copies' GPU time %s; measures %llu since the last summary",
                          u(current_), sessions_, candidates_.size(), fine, stretched, verifying, undecided, reverted,
                          notRead, rescaled, rescaling, s.scaleDraws * perFrame, settings_.sampleScale ? 1 : 0,
                          s.stretchDraws * perFrame, s.stretchCopies * perFrame, s.stretchReused * perFrame,
                          frames ? s.stretchIssueMs / frames : 0.0,
                          copies_.gpu_timings()
                              ? printf_string("%s depth, %s colour a copy (the last sampled, unseen readers' asked-size "
                                              "copies included)",
                                              copies_.last_gpu_ms(true) >= 0
                                                  ? printf_string("%.3f ms", copies_.last_gpu_ms(true)).c_str() : "-",
                                              copies_.last_gpu_ms(false) >= 0
                                                  ? printf_string("%.3f ms", copies_.last_gpu_ms(false)).c_str() : "-")
                                    .c_str()
                              : "not sampled yet",
                          u(s.measures)));
    }
    w1_summary(w1Since_, frames);
    w5_summary(frames);
    w2_summary(frames);
    w1Since_ = W1Counts();
    sinceSummary_ = Counts();
    summaryTime_ = now;
    summaryFrame_ = current_ == UINT64_MAX ? 0 : current_;
}

void W0::on_targets(void* c, uint32_t count, void* const* rtvs, void* dsv) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    w1_views_off(context);
    void* rtv0 = count && rtvs ? rtvs[0] : nullptr;
    uint32_t colours = 0;
    for (uint32_t i = 0; i < count && i < 8 && rtvs; ++i)
        colours += rtvs[i] != nullptr;
    const Target colour = describe(rtv0, false), depth = describe(dsv, true);
    if (!copies_.empty())
        note_writes(count, rtvs, dsv);
    w2_note_targets(count, rtvs);  // (W2: a game eye image drawn after OpenComposite copied it)
    boundRtv_ = rtv0;
    boundResource_ = const_cast<void*>(colour.resource);
    boundFormat_ = colour.format;
    boundSamples_ = colour.samples;
    boundW_ = rtv0 ? colour.width : depth.width;
    boundH_ = rtv0 ? colour.height : depth.height;
    drawnSinceBind_ = false;
    const BindKind kind = bind_kind(rtv0 != nullptr, colour, dsv != nullptr, depth, tracker_.width(), tracker_.height());
    boundKind_ = kind;
    tracker_.bind(kind, {colour.format, colours, dsv != nullptr});
    w1_targets(count, rtvs, dsv, kind);
    if (kind == BindKind::Scene) {
        costEyeW_ = boundW_;  // (0.9.5: the eye size drawn, for the cost's lines)
        costEyeH_ = boundH_;
        if (boundResource_ != sceneResource_ || !sceneWide_.known) {
            sceneResource_ = boundResource_;
            sceneWide_ = widened_of(sceneResource_);
        }
        if (depth.resource != depthResource_ || !depthWide_.known) {
            depthResource_ = const_cast<void*>(depth.resource);
            depthWide_ = widened_of(depthResource_);
        }
        // Every widened texture the eyes' scene binds (all its render targets and the depth), said once each.
        for (uint32_t i = 0; i <= count && i < 9; ++i) {
            void* view = i < count && rtvs ? rtvs[i] : (i == count ? dsv : nullptr);
            if (!view)
                continue;
            ID3D11Resource* res = nullptr;
            static_cast<ID3D11View*>(view)->GetResource(&res);
            if (!res)
                continue;
            const Widened w = widened_of(res);
            res->Release();
            if (!w.widened)
                continue;
            const std::string id = printf_string("%u/%u/%u", w.format, w.samples, i);
            if (std::find(widenedSaid_.begin(), widenedSaid_.end(), id) == widenedSaid_.end() && widenedSaid_.size() < 16) {
                widenedSaid_.push_back(id);
                const uint64_t extra = (static_cast<uint64_t>(w.w) * w.h - static_cast<uint64_t>(w.askedW) * w.askedH);
                log(printf_string("session %u: the eyes' scene binds a widened %s: %s x%u, asked %ux%u, made %ux%u (%llu "
                                  "extra texels a sample)",
                                  sessions_, i == count ? "depth" : printf_string("render target %u", i).c_str(),
                                  format_name(w.format).c_str(), w.samples, w.askedW, w.askedH, w.w, w.h,
                                  static_cast<unsigned long long>(extra)));
            }
        }
        if (!sceneSaid_) {
            sceneSaid_ = true;
            if (sceneWide_.widened && depthWide_.widened)
                log(printf_string("session %u: the eye's scene target and depth are widened (%ux%u -> %ux%u): W0 runs; %s",
                                  sessions_, sceneWide_.askedW, sceneWide_.askedH, sceneWide_.w, sceneWide_.h,
                                  device_note().c_str()));
            else
                log(printf_string("session %u: the eye's scene target %s and its depth %s: this session runs stock (the "
                                  "textures were made before the rule was armed, or on a device that isn't hooked; "
                                  "ac_widen %d, the rule %s); %s%s",
                                  sessions_, sceneWide_.widened ? "is widened" : "is NOT widened",
                                  depthWide_.widened ? "is widened" : "is NOT widened", settings_.widen ? 1 : 0,
                                  armed_.load() ? "armed" : "not armed", device_note().c_str(),
                                  not_widened_note().c_str()));
        }
    }
    // Eye 0's final: the eye-size 8-bit target its post's LAST 8-bit pass drew into (taken at that pass's first draw).
    finalPending_ = tracker_.phase() == Phase::Post && tracker_.eye() == 0 && kind == BindKind::Final8;
    // W2: each eye's final (the last eye-size 8-bit target its post binds), to know it in OpenComposite's copies.
    if (tracker_.phase() == Phase::Post && kind == BindKind::Final8)
        w2_note_final(boundResource_);
    look_targets(kind, static_cast<DXGI_FORMAT>(colour.format));
    if (resolveOn_) resolve_bind(kind);  // (0.9.18: the eye's binds counted, its final known)
}

void W0::on_clear_depth(void* c, void* dsv, uint32_t flags) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    w1_views_off(context);
    if (!(flags & D3D11_CLEAR_DEPTH) || !dsv)
        return;
    const Target cleared = describe(dsv, true);
    if (resolveOn_) resolve_call(ResolveCallKind::ClearDepth, const_cast<void*>(cleared.resource), 0);
    copies_.written(cleared.resource);
    if (w1Settings_.on && widened_of(const_cast<void*>(cleared.resource)).widened) {
        ++w1c_.clearsDepth;
        ++w1Since_.clearsDepth;
    }
    const int before = tracker_.eye();
    if (!tracker_.depth_clear(cleared))
        return;
    if (before == 0 && tracker_.eye() == 1) {
        eye0_final_done(context);
        look_eye_end(context, 0);
        resolve_eye_end(context, 0);  // (0.9.18)
    }
    w1_eye_start(context);
    w2_eye_start(context);
    cost_eye_start(context);
    mask_eye_start(tracker_.eye());
    if (tracker_.eye() == 0) {
        // The self-check's frames (the process's scene frames, counted at the frame's end: this frame is the next), and
        // the mid-scene check tried again where its grid couldn't judge.
        selfCheckPending_ = false;
        for (uint64_t at : kSelfCheckAt)
            selfCheckPending_ = selfCheckPending_ || sceneFramesTotal_ + 1 == at;
        selfCheckPending_ = selfCheckPending_ || (midRetryAt_ && sceneFramesTotal_ + 1 == midRetryAt_);
        selfCheckPending_ = selfCheckPending_ && settings_.checks && !quiet_;  // (0.9.0: only with ac_checks)
        dustPending_ = settings_.save && is_dust_frame(sceneFramesTotal_ + 1);
        midDone_ = postDone_ = false;
        cameraWanted_ = settings_.checks && !quiet_ && cameraReads_.size() < 8 &&
                        (!cameraRead_ || (current_ % kSummaryEvery) == kSummaryEvery - 3);
    }
}

void W0::on_clear_target(void* c, void* rtv) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    w1_views_off(static_cast<ID3D11DeviceContext*>(c));
    if (resolveOn_ && rtv) {  // (0.9.18: the watch's window)
        ID3D11Resource* cleared = nullptr;
        static_cast<ID3D11View*>(rtv)->GetResource(&cleared);
        resolve_call(ResolveCallKind::ClearTarget, cleared, 0);
        release(cleared);
    }
    if (w1Settings_.on && rtv) {
        ID3D11Resource* cleared = nullptr;
        static_cast<ID3D11View*>(rtv)->GetResource(&cleared);
        if (widened_of(cleared).widened) {
            ++w1c_.clearsColour;
            ++w1Since_.clearsColour;
        }
        release(cleared);
    }
    if (rtv && w2_sources_open()) {
        ID3D11Resource* cleared = nullptr;
        static_cast<ID3D11View*>(rtv)->GetResource(&cleared);
        w2_note_written(cleared);
        release(cleared);
    }
    if (copies_.empty() || !rtv)
        return;
    ID3D11Resource* resource = nullptr;
    static_cast<ID3D11View*>(rtv)->GetResource(&resource);
    copies_.written(resource);
    release(resource);
}

// Targets bound (while copies exist): every multisampled one is about to be written, so a copy of it is stale (a
// read-only depth isn't written). Conservative: a bind that draws nothing only costs a copy made again.
void W0::note_writes(uint32_t count, void* const* rtvs, void* dsv) {
    for (uint32_t i = 0; rtvs && i < count && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        auto* rtv = static_cast<ID3D11RenderTargetView*>(rtvs[i]);
        if (!rtv)
            continue;
        D3D11_RENDER_TARGET_VIEW_DESC d = {};
        rtv->GetDesc(&d);
        if (d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMS && d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
            continue;
        ID3D11Resource* resource = nullptr;
        rtv->GetResource(&resource);
        copies_.written(resource);
        release(resource);
    }
    if (auto* view = static_cast<ID3D11DepthStencilView*>(dsv)) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
        view->GetDesc(&d);
        if (!(d.Flags & D3D11_DSV_READ_ONLY_DEPTH)) {
            ID3D11Resource* resource = nullptr;
            view->GetResource(&resource);
            copies_.written(resource);
            release(resource);
        }
    }
}

void W0::on_draw(void* c, int32_t entry, uint32_t drawCount, uint32_t instances) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    // (0.9.7: timed only with ac_checks: a player's launch has no timers per draw)
    const bool timed = settings_.checks;
    LARGE_INTEGER start = {};
    if (timed)
        QueryPerformanceCounter(&start);
    unseenDraw_ = false;
    w1Draw_ = false;
    if (!drawnSinceBind_) {
        drawnSinceBind_ = true;
        if (finalPending_) {
            finalPending_ = false;
            finalResource_ = boundResource_;
        }
        tracker_.pass_drawn();
        // An eye's post starts: its scene part is over (W1's GPU stamp, room compares, ac_save; W2's snapshots).
        if (tracker_.phase() == Phase::Post && tracker_.eye() >= 0 && tracker_.eye() != w1PostEye_) {
            w1PostEye_ = tracker_.eye();
            w1_views_off(context);
            cost_scene_end(context);
            w1_scene_end(context);
            fence_scene_end(context, tracker_.eye());  // (0.9.17: before the upscaler's evaluation changes it)
            up_hw_resolve(context, tracker_.eye());  // (0.9.11: after a ResolveSubresource, the depth complete now)
            fence_post_start(context, tracker_.eye());  // (0.9.17: the cycle's marker after a ResolveSubresource)
            look_scene_end(context, tracker_.eye());
            resolve_post_start(tracker_.eye());  // (0.9.18: a ResolveSubresource after this is said so)
        }
        w2_pass_start();
        // The eyes' scene passes keep the game's own viewport: the whole eye at 0,0.
        if (boundKind_ == BindKind::Scene && tracker_.phase() == Phase::Scene) {
            ++counts_.sceneViewports;
            ++sinceSummary_.sceneViewports;
            const uint32_t W = tracker_.width(), H = tracker_.height();
            if (lastVpCount_ != 1 || lastVp_[0] != 0 || lastVp_[1] != 0 || lastVp_[2] != static_cast<float>(W) ||
                lastVp_[3] != static_cast<float>(H)) {
                ++counts_.sceneViewportsOther;
                ++sinceSummary_.sceneViewportsOther;
                sinceSummary_.lastOtherViewport = printf_string("%u viewport%s, the first %g,%g %gx%g", lastVpCount_,
                                                                lastVpCount_ == 1 ? "" : "s", lastVp_[0], lastVp_[1],
                                                                lastVp_[2], lastVp_[3]);
            }
        }
    }
    w2_census_draw();
    look_draw(context);
    if (resolveOn_) resolve_draw(context);  // (0.9.18: scene draws counted, the resolve's window, the post's shaders)
    if ((fgenLive_ || upLive_) && boundKind_ == BindKind::Scene)  // (0.9.8: cbCamera at each eye's first scene draw)
        fgen_scene_draw(context);
    if (cameraWanted_ && boundKind_ == BindKind::Scene && tracker_.eye() == 0) {  // cbCamera bound at eye 0's first draw
        cameraWanted_ = false;
        camera_copy(context);
    }
    // The twins' census of the eyes' scene draws, in the session's first frames and once per summary.
    if (!w1_candidate())
        w1_views_off(context);  // (W0's own draws below, and the game's draw, as stock)
    const bool sampled = boundKind_ == BindKind::Scene && tracker_.phase() == Phase::Scene &&
                         (counts_.sceneFrames < kSampledFrames || current_ % kSummaryEvery == kSummaryEvery - 2);
    if (sampled) {
        if (sampledLast_ != current_) {
            sampledLast_ = current_;
            ++counts_.sampledFrames;
        }
        ID3D11VertexShader* vs = nullptr;
        context->VSGetShader(&vs, nullptr, nullptr);
        ID3D11PixelShader* ps = nullptr;
        context->PSGetShader(&ps, nullptr, nullptr);
        const VsInfo vsi = vs ? vs_info(vs) : VsInfo();
        const PsInfo psi = ps ? ps_info(ps) : PsInfo();
        const bool vsTwin = vsi.twin, psTwin = psi.positionTwin;
        const bool vsUnseen = vs && marksSeen_ && !vsi.seen, psUnseen = ps && marksSeen_ && !psi.seen;
        ++counts_.sceneDraws;
        ++sinceSummary_.sceneDraws;
        counts_.sceneDrawsVsTwin += vsTwin ? 1 : 0;
        sinceSummary_.sceneDrawsVsTwin += vsTwin ? 1 : 0;
        counts_.sceneDrawsPsTwin += psTwin ? 1 : 0;
        sinceSummary_.sceneDrawsPsTwin += psTwin ? 1 : 0;
        counts_.sceneDrawsVsUnseen += vsUnseen ? 1 : 0;
        sinceSummary_.sceneDrawsVsUnseen += vsUnseen ? 1 : 0;
        counts_.sceneDrawsPsUnseen += psUnseen ? 1 : 0;
        sinceSummary_.sceneDrawsPsUnseen += psUnseen ? 1 : 0;
        release(vs);
        release(ps);
    }
    stretchDraw_ = stretchMeasured_ = scaleDraw_ = false;
    measureCandidate_ = -1;
    if (sceneWide_.widened || depthWide_.widened)
        dims_check(context);
    if (settings_.depthCopyFix && (sceneWide_.widened || depthWide_.widened) && !swapped_ && unseenSwaps_.empty()) {
        if (settings_.stretchMeasure)
            stretch_candidates(context, entry, drawCount, instances);
        else
            depth_copy_fix(context, entry, drawCount, instances);
    }
    if ((selfCheckPending_ || dustPending_) && !midDone_ && check_ == Check::None)
        mid_check_before(context, entry, drawCount, instances);
    if (uiLive_)
        fgen_ui_draw(context);  // (0.9.9: the UI mask: is this the HUD's draw? Before W1 binds its twins)
    const double ms = (timed ? ms_since(start) : 0.0);
    counts_.checkMs += ms;
    sinceSummary_.checkMs += ms;
    if (fenceOn_)
        fence_draw_before(context);  // (0.9.17: before W1 reads fenceA2c_)
    else
        fenceA2c_ = false;
    w1_before(context, entry);  // (timed on its own)
    carsDoubled_ = w1Draw_;     // (0.9.11: the cars census: this draw doubled into the focus view)
    if (fenceOn_) fence_draw_after_w1(context);  // (0.9.17: the census's path, phase i's guard: right before the draw)
}

void W0::on_draw_after(void* c, int32_t entry, uint32_t count, uint32_t start) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    if (w1Draw_)
        w1_after(context);
    if (fenceOn_)
        fence_draw_after(context);  // (0.9.17: phase i's sample mask put back; the marker after a resolve draw)
    if (resolveOn_ || resolveRecord_)
        resolve_draw_after(context);  // (0.9.18: the resolve draw recorded; phase k's box after it; 0.9.19: the fix)
    look_draw_after(context);
    if (check_ == Check::None && !swapped_ && unseenSwaps_.empty() && measureCandidate_ < 0)
        return;
    if (check_ != Check::None)
        self_check(context);  // the pass's output as the draw left it
    if (check_ == Check::Mid)
        grid_read(context);
    if (check_ == Check::Mid && midSave_)
        save_mid(context);
    if (measureCandidate_ >= 0)
        measure_after(context);  // the stretch candidate's output as the draw left it
    if (swapped_)
        restore(context);
    if (!unseenSwaps_.empty())
        restore_unseen(context);
    if (check_ == Check::Mid && checkChanged_ && selfCheckPending_)
        negative_control(context, entry, count, start);  // the game's own state again: the draw as it was
    release(checkSrv_);
    check_ = Check::None;
}

const W0::PsInfo& W0::ps_info(ID3D11PixelShader* ps) {
    if (const PsInfo* last = psLast_.find(ps))
        return *last;
    if (const auto it = psInfo_.find(ps); it != psInfo_.end()) {
        psLast_.remember(ps, &it->second);  // (node-based map: the reference stays until the cache is cleared)
        return it->second;
    }
    PsInfo info;
    UINT seen = 0, seenSize = sizeof(seen);
    info.seen = SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewShaderSeen, &seenSize, &seen)) && seen == 1;
    UINT size = sizeof(info.registers);
    info.marked = SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewMsDimsRegisters, &size, info.registers)) &&
                  size == sizeof(info.registers);
    if (info.marked) {
        UINT ts = sizeof(info.twin);
        if (FAILED(ps->GetPrivateData(sqvfr::kMultiViewMsDimsTwin, &ts, &info.twin)))
            info.twin = nullptr;
    }
    sqvfr::MultiViewShaderIdentity id;
    UINT idSize = sizeof(id);
    if (SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewShaderIdentity, &idSize, &id)) && idSize >= 16) {
        info.identified = true;
        info.hash = id.hash;
        info.facts = id.facts;
    }
    UINT ps2 = sizeof(info.posTwin);
    if (FAILED(ps->GetPrivateData(sqvfr::kMultiViewPixelPositionTwin, &ps2, &info.posTwin)))
        info.posTwin = nullptr;  // (held while cached: W1 binds it)
    info.positionTwin = info.posTwin != nullptr;
    // 0.3.7: the registers it declares, those it samples through a Texture2D declaration, its sample-scale twin.
    sqvfr::MultiViewShaderResources resources;
    UINT resourcesSize = sizeof(resources);
    if (SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewShaderResources, &resourcesSize, &resources)) &&
        resourcesSize >= sizeof(resources)) {
        info.resourcesKnown = true;
        std::memcpy(info.declared, resources.declared, sizeof(info.declared));
    }
    UINT scaleSize = sizeof(info.scaleRegisters);
    if (SUCCEEDED(ps->GetPrivateData(sqvfr::kMultiViewSampleScaleRegisters, &scaleSize, info.scaleRegisters)) &&
        scaleSize == sizeof(info.scaleRegisters)) {
        UINT ts = sizeof(info.scaleTwin);
        if (FAILED(ps->GetPrivateData(sqvfr::kMultiViewSampleScaleTwin, &ts, &info.scaleTwin)))
            info.scaleTwin = nullptr;
    } else {
        std::memset(info.scaleRegisters, 0, sizeof(info.scaleRegisters));
    }
    if (psInfo_.size() >= kCacheMax)
        clear_ps_cache();
    const PsInfo& made = psInfo_.emplace(ps, info).first->second;
    psLast_.remember(ps, &made);
    return made;
}

const W0::VsInfo& W0::vs_info(ID3D11VertexShader* vs) {
    if (const VsInfo* last = vsLast_.find(vs))
        return *last;
    if (const auto it = vsInfo_.find(vs); it != vsInfo_.end()) {
        vsLast_.remember(vs, &it->second);
        return it->second;
    }
    const int32_t backend = host_ && host_->size >= offsetof(SqvfrHost, multi_view_shaders_backend) + sizeof(void*) &&
                                    host_->multi_view_shaders_backend
                                ? host_->multi_view_shaders_backend()
                                : SQVFR_MVS_BACKEND_NONE;
    // Both twins, held while cached (W1 binds them; W0 counts the backend's).
    VsInfo info;
    UINT size = sizeof(info.nvTwin);
    if (FAILED(vs->GetPrivateData(sqvfr::kMultiViewTwin, &size, &info.nvTwin)))
        info.nvTwin = nullptr;
    size = sizeof(info.instTwin);
    if (FAILED(vs->GetPrivateData(sqvfr::kMultiViewInstancedTwin, &size, &info.instTwin)))
        info.instTwin = nullptr;
    info.twin = (backend == SQVFR_MVS_BACKEND_INSTANCED ? info.instTwin : info.nvTwin) != nullptr;
    UINT seen = 0, seenSize = sizeof(seen);
    info.seen = SUCCEEDED(vs->GetPrivateData(sqvfr::kMultiViewShaderSeen, &seenSize, &seen)) && seen == 1;
    sqvfr::MultiViewShaderIdentity id;
    UINT idSize = sizeof(id);
    if (SUCCEEDED(vs->GetPrivateData(sqvfr::kMultiViewShaderIdentity, &idSize, &id)) && idSize >= 16) {
        info.identified = true;
        info.hash = id.hash;
        info.facts = id.facts;
    }
    if (vsInfo_.size() >= kCacheMax)
        clear_vs_cache();
    const VsInfo& made = vsInfo_.emplace(vs, info).first->second;
    vsLast_.remember(vs, &made);
    return made;
}

// The draw about to go on: a pixel shader that asks a widened multisampled texture its size draws with its MS-dims
// twin, the asked size in its row; put back in on_draw_after. A pixel shader the service never saw made (no seen mark,
// with a core that marks them) reads asked-size copies of the widened multisampled textures it reads (unseen_reader).
void W0::dims_check(ID3D11DeviceContext* context) {
    ID3D11PixelShader* ps = nullptr;
    ID3D11ClassInstance* instances[16] = {};
    UINT n = 16;
    context->PSGetShader(&ps, instances, &n);
    if (!ps) {
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    const PsInfo& info = ps_info(ps);
    if (marksSeen_ && !info.seen) {
        unseen_reader(context, ps);
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    if (!info.marked) {
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    // The registers it asks: each texture bound there, its size as the game asked for it.
    sqvfr::MultiViewPixelConstants k = {};
    bool anyWidened = false;
    uint32_t highest = 0, widenedRegister = 0;
    ID3D11ShaderResourceView* widenedSrv = nullptr;
    for (uint32_t reg = 0; reg < 128; ++reg) {
        if (!((info.registers[reg / 32] >> (reg % 32)) & 1))
            continue;
        ID3D11ShaderResourceView* srv = nullptr;
        context->PSGetShaderResources(reg, 1, &srv);
        if (!srv)
            continue;
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);
        const Widened w = res ? widened_of(res) : Widened();
        uint32_t aw = w.askedW, ah = w.askedH;
        if (!w.widened && res) {  // its own size (GetDesc of a texture not widened is its real one)
            ID3D11Texture2D* t = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
                D3D11_TEXTURE2D_DESC d = {};
                t->GetDesc(&d);
                aw = d.Width;
                ah = d.Height;
                t->Release();
            }
        }
        release(res);
        sqvfr::multi_view_ms_dims(k, reg, aw, ah);
        highest = std::max(highest, reg);
        if (w.widened && !anyWidened) {
            anyWidened = true;
            widenedRegister = reg;
            widenedSrv = srv;
            srv = nullptr;
        }
        release(srv);
    }
    if (!anyWidened) {
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    if (!info.twin) {
        ++counts_.unhandled;
        ++sinceSummary_.unhandled;
        release(widenedSrv);
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    // The constant buffer (the whole MultiViewPixelConstants, written when a row changed).
    if (!dimsCb_) {
        D3D11_BUFFER_DESC bd = {sizeof(sqvfr::MultiViewPixelConstants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0,
                                0, 0};
        if (FAILED(device_->CreateBuffer(&bd, nullptr, &dimsCb_)))
            dimsCb_ = nullptr;
    }
    if (!dimsCb_) {
        release(widenedSrv);
        release(ps);
        for (UINT i = 0; i < n && i < 16; ++i)
            release(instances[i]);
        return;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(&k);
    if (dimsUploaded_.size() != sizeof(k) || std::memcmp(dimsUploaded_.data(), bytes, sizeof(k)) != 0) {
        context->UpdateSubresource(dimsCb_, 0, nullptr, &k, 0, 0);
        dimsUploaded_.assign(bytes, bytes + sizeof(k));
    }
    (void)highest;
    // The game's pixel shader and slot 9 kept for draw_after; the twin and the sizes bound.
    prevPs_ = ps;
    std::memcpy(prevInstances_, instances, sizeof(instances));
    prevInstanceCount_ = n;
    prevCb_ = nullptr;
    context->PSGetConstantBuffers(kPixelSlot, 1, &prevCb_);
    context->PSSetConstantBuffers(kPixelSlot, 1, &dimsCb_);
    context->PSSetShader(info.twin, instances, n);
    swapped_ = true;
    release(swapDepthSrv_);
    swapDepthSrv_ = widenedSrv;
    swapRegister_ = widenedRegister;
    ++counts_.dimsDraws;
    ++sinceSummary_.dimsDraws;
    const int e = tracker_.eye();
    const std::string where = e < 0 ? std::string("no eye")
                              : printf_string("eye %d %s, a %s x%u %s pass", e, phase_name(tracker_.phase()),
                                              format_name(boundFormat_).c_str(), boundSamples_,
                                              boundW_ == tracker_.width() && boundH_ == tracker_.height() ? "eye-size"
                                                                                                         : "other-size");
    if (sinceSummary_.dimsPasses.find(where) == std::string::npos && sinceSummary_.dimsPasses.size() < 400)
        sinceSummary_.dimsPasses += (sinceSummary_.dimsPasses.empty() ? "" : "; ") + where;
    check_before(context, nullptr);
}

bool W0::bind_scale_twin(ID3D11DeviceContext* context, ID3D11PixelShader* twin, const Candidate& c) {
    if (!twin || swapped_ || !device_)
        return false;
    // Each widened source's row: asked / real (ac_sample_scale_fail: every row 1, the twin repairing nothing).
    sqvfr::MultiViewPixelConstantsScaled k = {};
    if (!settings_.sampleScaleFail)
        for (uint32_t i = 0; i < c.nSources; ++i) {
            const StretchSource& s = c.sources[i];
            sqvfr::multi_view_sample_scale(k, s.slot, s.w.askedW, s.w.askedH, s.w.w, s.w.h);
        }
    if (!scaleCb_) {
        D3D11_BUFFER_DESC bd = {sizeof(k), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device_->CreateBuffer(&bd, nullptr, &scaleCb_)))
            scaleCb_ = nullptr;
    }
    if (!scaleCb_)
        return false;
    const auto* bytes = reinterpret_cast<const uint8_t*>(&k);
    if (scaleUploaded_.size() != sizeof(k) || std::memcmp(scaleUploaded_.data(), bytes, sizeof(k)) != 0) {
        context->UpdateSubresource(scaleCb_, 0, nullptr, &k, 0, 0);
        scaleUploaded_.assign(bytes, bytes + sizeof(k));
    }
    // The game's pixel shader (with its class instances) and pixel slot kept for draw_after (restore); the twin bound.
    ID3D11ClassInstance* instances[16] = {};
    UINT n = 16;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, instances, &n);
    prevPs_ = ps;
    std::memcpy(prevInstances_, instances, sizeof(instances));
    prevInstanceCount_ = n;
    prevCb_ = nullptr;
    context->PSGetConstantBuffers(kPixelSlot, 1, &prevCb_);
    context->PSSetConstantBuffers(kPixelSlot, 1, &scaleCb_);
    context->PSSetShader(twin, instances, n);
    swapped_ = true;
    return true;
}

std::string W0::pass_kind() const {
    const int e = tracker_.eye();
    if (e < 0)
        return "no eye";
    if (tracker_.phase() == Phase::Post)
        return printf_string("eye %d post", e);
    return printf_string(boundKind_ == BindKind::Scene ? "eye %d scene" : "eye %d side pass", e);
}

// A draw whose pixel shader the service never saw made: each widened multisampled texture it has bound is swapped for its
// asked-size copy (made or refreshed now, the game's state restored; ac_unseen_copy), the game's view put back in
// on_draw_after. The shader's bytecode isn't known, so every widened multisampled view bound counts as read.
void W0::unseen_reader(ID3D11DeviceContext* context, ID3D11PixelShader* ps) {
    constexpr UINT kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    ID3D11ShaderResourceView* srvs[kSlots] = {};
    context->PSGetShaderResources(0, kSlots, srvs);
    ID3D11ShaderResourceView* midDepth = nullptr;
    bool any = false;
    const bool timed =
        settings_.checks && (counts_.sceneFrames < kSampledFrames || current_ % kSummaryEvery == kSummaryEvery - 2);
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        ID3D11ShaderResourceView* srv = srvs[slot];
        if (!srv)
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srv->GetDesc(&sd);
        if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMS && sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY)
            continue;
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);
        const Widened w = widened_of(res);
        bool depth = false;
        if (w.widened) {
            ID3D11Texture2D* t = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
                D3D11_TEXTURE2D_DESC d = {};
                t->GetDesc(&d);
                depth = (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
                t->Release();
            }
        }
        release(res);
        if (!w.widened)
            continue;
        any = true;
        if (std::find(unseenShaders_.begin(), unseenShaders_.end(), ps) == unseenShaders_.end() &&
            unseenShaders_.size() < 256) {
            unseenShaders_.push_back(ps);
            const std::string kind = printf_string("%s reads the %s %s", pass_kind().c_str(), depth ? "depth" : "colour",
                                                   format_name(sd.Format).c_str());
            if (unseenKinds_.find(kind) == std::string::npos && unseenKinds_.size() < 400)
                unseenKinds_ += (unseenKinds_.empty() ? "" : "; ") + kind;
        }
        const bool said = std::any_of(unseenSaid_.begin(), unseenSaid_.end(),
                                      [&](const UnseenReader& r) { return r.ps == ps && r.slot == slot; });
        if (!said && unseenSaid_.size() < kSaidMax) {
            unseenSaid_.push_back({ps, slot});
            log(printf_string("session %u: unseen reader: pixel shader %p (no seen mark: made before the multi-view "
                              "service saw the device, so no twin) reads a widened multisampled %s, view %s x%u (asked "
                              "%ux%u, made %ux%u), at t%u in %s, drawing into %s x%u %ux%u: %s",
                              sessions_, static_cast<const void*>(ps), depth ? "depth" : "colour",
                              format_name(sd.Format).c_str(), w.samples, w.askedW, w.askedH, w.w, w.h, slot,
                              pass_kind().c_str(), boundRtv_ ? format_name(boundFormat_).c_str() : "no colour",
                              boundSamples_, boundW_, boundH_,
                              settings_.unseenCopy ? "its asked-size copy bound for its draws"
                                                   : "left as it is (ac_unseen_copy 0)"));
        }
        if (depth && !midDepth) {
            midDepth = srv;
            midDepth->AddRef();
        }
        if (!settings_.unseenCopy) {
            ++counts_.notCopied;
            ++sinceSummary_.notCopied;
            continue;
        }
        if (timed)
            copies_.time_next();
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        AskedCopies::Outcome outcome = AskedCopies::Outcome::Skipped;
        std::string why;
        w1_views_off(context);  // (the copy is drawn as stock)
        ID3D11ShaderResourceView* copy = copies_.get(context, srv, w.askedW, w.askedH, outcome, why);
        const double ms = ms_since(t0);
        counts_.copyIssueMs += ms;
        sinceSummary_.copyIssueMs += ms;
        if (!copy) {
            ++counts_.copiesSkipped;
            ++sinceSummary_.copiesSkipped;
            if (std::find(skippedSaid_.begin(), skippedSaid_.end(), why) == skippedSaid_.end() &&
                skippedSaid_.size() < kSaidMax) {
                skippedSaid_.push_back(why);
                log(printf_string("session %u: an unseen reader's widened view at t%u NOT copied (%s): the draw reads it "
                                  "as it is",
                                  sessions_, slot, why.c_str()));
            }
            continue;
        }
        if (outcome == AskedCopies::Outcome::Copied) {
            ++counts_.copies;
            ++sinceSummary_.copies;
        } else {
            ++counts_.copiesReused;
            ++sinceSummary_.copiesReused;
        }
        context->PSSetShaderResources(slot, 1, &copy);
        unseenSwaps_.push_back({slot, srv, copy});  // the game's view's reference kept until it goes back
        srvs[slot] = nullptr;
    }
    for (ID3D11ShaderResourceView*& srv : srvs)
        release(srv);
    unseenDraw_ = any;
    if (any) {
        ++counts_.unseenDraws;
        ++sinceSummary_.unseenDraws;
    }
    check_before(context, midDepth);
    release(midDepth);
}

void W0::restore_unseen(ID3D11DeviceContext* context) {
    for (UnseenSwap& s : unseenSwaps_) {
        context->PSSetShaderResources(s.slot, 1, &s.game);
        release(s.game);
        release(s.copy);
    }
    unseenSwaps_.clear();
}

// Whether the draw about to go on is one a self-check frame compares (eye 0's): the mid-scene depth copy (the first
// eye-size R32F side pass in its scene part reading the widened multisampled depth, `midDepth` from the unseen path or
// the twin's), or the post's (the first eye-size R32F post pass drawn by an MS-dims twin).
void W0::check_before(ID3D11DeviceContext* context, ID3D11ShaderResourceView* midDepth) {
    check_ = Check::None;
    checkChanged_ = false;
    if ((!selfCheckPending_ && !dustPending_) || tracker_.eye() != 0)
        return;
    if (!boundRtv_ || boundFormat_ != DXGI_FORMAT_R32_FLOAT || boundSamples_ > 1 || boundW_ != tracker_.width() ||
        boundH_ != tracker_.height())
        return;
    (void)midDepth;  // the mid-scene copy is found by what it writes (mid_check_before), whatever it reads
    if (tracker_.phase() == Phase::Post && swapped_ && swapDepthSrv_ && !postDone_) {
        postDone_ = true;
        cb_dump(context, prevPs_, "post depth copy", false);  // the game's shader's marks; its twin bound
        if (!selfCheckPending_)
            return;  // an ac_save frame alone: dumped, not compared
        check_ = Check::Post;
        checkSrv_ = swapDepthSrv_;
        checkSrv_->AddRef();
        checkChanged_ = true;
    }
}

ID3D11ShaderResourceView* W0::own_depth_view() {
    if (depthViewOf_ != depthResource_) {
        release(depthSrv_);
        depthViewOf_ = depthResource_;
        depthSrvTried_ = false;
    }
    if (depthSrv_ || depthSrvTried_ || !depthResource_)
        return depthSrv_;
    depthSrvTried_ = true;
    auto* res = static_cast<ID3D11Resource*>(depthResource_);
    ID3D11Texture2D* t = nullptr;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t)
        return nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    t->GetDesc(&d);
    t->Release();
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = depth_read_format(d.Format);
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    if (sd.Format == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count < 2 || !(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
        FAILED(device_->CreateShaderResourceView(res, &sd, &depthSrv_))) {
        depthSrv_ = nullptr;
        log(printf_string("self-check: the eye's depth (format %u x%u, bind 0x%x) can't be read by a shader of W0's: A "
                          "is the mid-scene pass's own multisampled depth read",
                          static_cast<unsigned>(d.Format), d.SampleDesc.Count, d.BindFlags));
    }
    return depthSrv_;
}

// The mid-scene depth copy by what it writes (see mod_w0.h); its multisampled reads said in its line.
bool W0::mid_copy_shape(int32_t entry, uint32_t count, uint32_t instances) const {
    if (tracker_.eye() < 0 || tracker_.phase() != Phase::Scene || boundKind_ == BindKind::Scene || !boundRtv_ ||
        boundFormat_ != DXGI_FORMAT_R32_FLOAT || boundSamples_ > 1 || boundW_ != tracker_.width() ||
        boundH_ != tracker_.height())
        return false;
    const bool fullScreenCount = count == 3 || count == 4 || count == 6;
    const bool plain = entry == SQVFR_D3D11_DRAW || entry == SQVFR_D3D11_DRAW_INDEXED ||
                       ((entry == SQVFR_D3D11_DRAW_INSTANCED || entry == SQVFR_D3D11_DRAW_INDEXED_INSTANCED) &&
                        instances == 1);
    const bool covers = lastVpCount_ >= 1 && lastVp_[0] == 0 && lastVp_[1] == 0 &&
                        lastVp_[2] == static_cast<float>(tracker_.width()) &&
                        lastVp_[3] == static_cast<float>(tracker_.height());
    return plain && fullScreenCount && covers;
}

void W0::mid_check_before(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances) {
    // Either eye's (0.4.0): the first pass of the shape in the frame, eye 0's or, where eye 0 drew none, eye 1's.
    if (tracker_.eye() < 0 || !mid_copy_shape(entry, count, instances))
        return;
    midEye_ = tracker_.eye();
    // What it reads: its multisampled views (as bound now: W0's asked-size copy where it swapped one in).
    constexpr UINT kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    ID3D11ShaderResourceView* srvs[kSlots] = {};
    context->PSGetShaderResources(0, kSlots, srvs);
    midReads_.clear();
    ID3D11ShaderResourceView* fallback = nullptr;
    for (uint32_t slot = 0; slot < kSlots; ++slot) {
        ID3D11ShaderResourceView* srv = srvs[slot];
        if (!srv)
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srv->GetDesc(&sd);
        if (sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS) {
            ID3D11Resource* res = nullptr;
            srv->GetResource(&res);
            const CopySide s = side_of(res);
            if (midReads_.size() < 300)
                midReads_ += printf_string("%st%u %s view of %s", midReads_.empty() ? "" : ", ", slot,
                                           format_name(sd.Format).c_str(), side_text(s).c_str());
            if (!fallback && (sd.Format == DXGI_FORMAT_R32_FLOAT || sd.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS)) {
                fallback = srv;
                fallback->AddRef();
            }
            release(res);
        }
        release(srvs[slot]);
    }
    if (midReads_.empty())
        midReads_ = "no multisampled texture";
    ID3D11ShaderResourceView* a = own_depth_view();
    midOwnDepth_ = a != nullptr;
    if (!a)
        a = fallback;
    if (!a) {
        midDone_ = true;
        log(printf_string("self-check (scene frame %llu): the mid-scene depth copy found (eye %d, reads %s) but neither "
                          "W0's view of the eye's depth nor a multisampled depth it reads: not compared",
                          static_cast<unsigned long long>(sceneFramesTotal_ + 1), midEye_, midReads_.c_str()));
        return;
    }
    midDone_ = true;
    check_ = Check::Mid;
    release(checkSrv_);
    checkSrv_ = a;
    checkSrv_->AddRef();
    release(fallback);
    checkChanged_ = swapped_ || !unseenSwaps_.empty();
    midSave_ = dustPending_;
    // What its shader is fed (its constants; the game's shader's marks: the bound one may be its MS-dims twin).
    ID3D11PixelShader* ps = nullptr;
    if (!swapped_)
        context->PSGetShader(&ps, nullptr, nullptr);
    cb_dump(context, swapped_ ? prevPs_ : ps, "mid-scene depth copy", false);
    release(ps);
}

void W0::save_mid(ID3D11DeviceContext* context) {
    midSave_ = false;
    const uint32_t W = tracker_.width(), H = tracker_.height();
    const auto n = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    ID3D11Resource* copy = nullptr;
    if (boundRtv_)
        static_cast<ID3D11View*>(boundRtv_)->GetResource(&copy);
    if (!copy || !checkSrv_ || !make_check_tools() || !check_textures()) {
        release(copy);
        log(printf_string("ac_save (scene frame %llu): the mid-scene copy or the eye's depth couldn't be drawn for saving",
                          n));
        return;
    }
    if (!saveMs_) {
        ID3DBlob *ms = nullptr, *flat = nullptr;
        if (compile("SaveMs", "ps_4_1", &ms) && compile("SaveFlat", "ps_4_1", &flat)) {
            device_->CreatePixelShader(ms->GetBufferPointer(), ms->GetBufferSize(), nullptr, &saveMs_);
            device_->CreatePixelShader(flat->GetBufferPointer(), flat->GetBufferSize(), nullptr, &saveFlat_);
        }
        release(ms);
        release(flat);
    }
    ID3D11ShaderResourceView* flatSrv = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    const bool viewOk = SUCCEEDED(device_->CreateShaderResourceView(copy, &sd, &flatSrv));
    release(copy);
    if (!saveMs_ || !saveFlat_ || !viewOk) {
        release(flatSrv);
        log(printf_string("ac_save (scene frame %llu): the save's shaders or the copy's view couldn't be made", n));
        return;
    }
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(checkVs_, nullptr, 0);
    deferred_->RSSetViewports(1, &vp);
    deferred_->OMSetRenderTargets(1, &checkArtv_, nullptr);
    deferred_->PSSetShader(saveMs_, nullptr, 0);
    deferred_->PSSetShaderResources(0, 1, &checkSrv_);
    deferred_->Draw(3, 0);
    deferred_->OMSetRenderTargets(1, &checkBrtv_, nullptr);
    deferred_->PSSetShader(saveFlat_, nullptr, 0);
    deferred_->PSSetShaderResources(0, 1, &flatSrv);
    deferred_->Draw(3, 0);
    ID3D11CommandList* list = nullptr;
    bool a = false, b = false;
    if (SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list) {
        context->ExecuteCommandList(list, TRUE);  // the game's state as it was
        list->Release();
        const int32_t rect[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
        const std::string ta = printf_string("ac-W0-eye-depth-sample0-eye%d-scene-frame%llu", midEye_, n);
        const std::string tb = printf_string("ac-W0-mid-scene-depth-copy-eye%d-scene-frame%llu", midEye_, n);
        a = sqvfr::save_region(host_, context, checkA_, rect, ta.c_str());
        b = sqvfr::save_region(host_, context, checkB_, rect, tb.c_str());
    }
    release(flatSrv);
    log(printf_string("ac_save (scene frame %llu, a dust frame): the eye's depth (%s, sample 0) %s, the mid-scene depth "
                      "copy's output (reads %s) %s; grey = the raw value (0 black, 1 white, sRGB-encoded; the \"save\" "
                      "lines name the files, in the captures folder)",
                      n, midOwnDepth_ ? "W0's own read" : "the pass's own multisampled read", a ? "queued" : "NOT queued",
                      midReads_.c_str(), b ? "queued" : "NOT queued"));
}

void W0::restore(ID3D11DeviceContext* context) {
    context->PSSetShader(prevPs_, prevInstances_, prevInstanceCount_);
    context->PSSetConstantBuffers(kPixelSlot, 1, &prevCb_);
    release(prevPs_);
    for (uint32_t i = 0; i < prevInstanceCount_ && i < 16; ++i)
        release(prevInstances_[i]);
    prevInstanceCount_ = 0;
    release(prevCb_);
    swapped_ = false;
}

void W0::on_clear_state(void* c) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    w1_views_off(static_cast<ID3D11DeviceContext*>(c));
    finalPending_ = false;
    if (resolveOn_) resolve_call(ResolveCallKind::ClearState, nullptr, 0);
    boundRtv_ = boundResource_ = nullptr;
    boundW_ = boundH_ = 0;
    boundKind_ = BindKind::None;
    lastVpCount_ = 0;
}

void W0::on_viewports(void* c, uint32_t count, const void* in) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    tracker_.viewports_set(count);
    lastVpCount_ = count;
    if (count && in) {
        const auto* v = static_cast<const D3D11_VIEWPORT*>(in);
        lastVp_[0] = v->TopLeftX;
        lastVp_[1] = v->TopLeftY;
        lastVp_[2] = v->Width;
        lastVp_[3] = v->Height;
    }
}

void W0::on_resolve(void* c, void* dst, void* src) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    w1_views_off(static_cast<ID3D11DeviceContext*>(c));
    copies_.written(dst);
    w2_note_written(dst);
    if (widened_of(dst).widened || widened_of(src).widened) {
        ++counts_.resolvesWidened;
        ++sinceSummary_.resolvesWidened;
    }
}

// ---- The game's copies and resolves around widened textures ----

CopySide W0::side_of(void* resource) const {
    CopySide s;
    auto* r = static_cast<ID3D11Resource*>(resource);
    if (!r)
        return s;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return s;
    ID3D11Texture2D* t = nullptr;
    if (FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t)
        return s;
    D3D11_TEXTURE2D_DESC d = {};
    t->GetDesc(&d);  // a widened texture's asked size (GetDesc answering it): the real one from its record below
    t->Release();
    s.texture = true;
    s.format = d.Format;
    s.samples = d.SampleDesc.Count;
    s.width = s.askedW = d.Width;
    s.height = s.askedH = d.Height;
    s.bind = d.BindFlags;
    s.usage = d.Usage;
    s.layers = d.ArraySize;
    SqvfrTextureWidened w;
    if (sqvfr::texture_widened(host_, resource, w)) {
        s.widened = true;
        s.askedW = w.askedWidth;
        s.askedH = w.askedHeight;
        s.width = w.width;
        s.height = w.height;
    }
    return s;
}

std::string W0::side_text(const CopySide& s) const {
    if (!s.texture)
        return "not a 2D texture";
    return printf_string("%s x%u %ux%u (%s, bind 0x%x%s)", format_name(s.format).c_str(), s.samples, s.width, s.height,
                         s.widened ? "widened" : "as asked", s.bind,
                         s.usage ? printf_string(", usage %u", s.usage).c_str() : "");
}

std::string W0::place_text() const {
    const int e = tracker_.eye();
    if (e < 0)
        return "outside the eyes";
    if (tracker_.phase() == Phase::Post)
        return printf_string("eye %d post", e);
    if (boundKind_ == BindKind::Scene)
        return printf_string("eye %d scene group %u", e, tracker_.group());
    return printf_string("eye %d scene after group %u", e, tracker_.group());
}

void W0::copy_seen(const char* kind, const CopySide& src, const CopySide& dst, CopyPlan plan, bool replacedOk,
                   const std::string& note) {
    const bool touchesWidened = src.widened || dst.widened;
    const char* word = "";
    std::string outcome;
    switch (plan) {
        case CopyPlan::Through:
            word = touchesWidened ? "through" : "through-unwidened";
            outcome = touchesWidened ? "through (sizes match)" : "through (neither widened)";
            break;
        case CopyPlan::ThroughStockFails:
            word = "stock-fails";
            outcome = "through (D3D11 refuses it at any size: " + note + ")";
            break;
        case CopyPlan::Replace:
            word = replacedOk ? "replaced" : "replace-failed";
            outcome = replacedOk ? "REPLACED (" + note + ")"
                                 : "FAILED: W0's own copy couldn't be made (" + note + "): let through, D3D11 drops it";
            break;
        case CopyPlan::Cannot:
            word = "cannot";
            outcome = "CANNOT be copied: " + note + " (let through, D3D11 drops it)";
            break;
        case CopyPlan::Fails:
            word = "fails";
            outcome = "DROPPED by D3D11 (sizes differ; ac_copy_fix 0: let through)";
            break;
    }
    Counts* both[2] = {&counts_, &sinceSummary_};
    for (Counts* c : both) {
        if (!touchesWidened) {
            ++c->gameCopiesUnwidened;
            continue;
        }
        ++c->gameCopies;
        if (plan == CopyPlan::Through)
            ++c->gameCopiesThrough;
        else if (plan == CopyPlan::ThroughStockFails)
            ++c->gameCopiesStockFail;
        else if (plan == CopyPlan::Replace && replacedOk)
            ++c->gameCopiesReplaced;
        else
            ++c->gameCopiesFailed;
    }
    const std::string key = printf_string("%s|%u/%u/%ux%u/%d/%x|%u/%u/%ux%u/%d/%x|%s", kind, src.format, src.samples,
                                          src.width, src.height, src.widened ? 1 : 0, src.bind, dst.format, dst.samples,
                                          dst.width, dst.height, dst.widened ? 1 : 0, dst.bind, word);
    if (std::find(copySaid_.begin(), copySaid_.end(), key) != copySaid_.end())
        return;
    if (copySaid_.size() >= kCopySaidMax) {
        if (copyNotSaid_++ == 0)
            log(printf_string("session %u: copy: more than %u distinct copies or resolves: the rest only counted", sessions_,
                              kCopySaidMax));
        return;
    }
    copySaid_.push_back(key);
    log(printf_string("copy: %s %s -> %s in %s: %s", kind, side_text(src).c_str(), side_text(dst).c_str(),
                      place_text().c_str(), outcome.c_str()));
}

bool W0::on_copy(void* c, const SqvfrCopyCall* call) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    w1_views_off(context);
    if (!call || !call->dst || !call->src)
        return false;
    w2_note_written(call->dst);
    w2_note_copy(context, *call);  // (W2: an eye's final copied into OpenComposite's swapchain image)
    if (resolveOn_) resolve_call(ResolveCallKind::Copy, call->dst, call->entry == SQVFR_D3D11_COPY_RESOURCE ? 0 : 1);
    copies_.written(call->dst);  // an asked-size copy of the destination is stale
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    const CopySide src = side_of(call->src), dst = side_of(call->dst);
    const uint32_t W = offeredW_.load(), H = offeredH_.load();
    const auto eyeMs = [&](const CopySide& s) { return s.samples > 1 && s.askedW == W && s.askedH == H; };
    bool replaced = false;
    if (src.texture && dst.texture && (src.widened || dst.widened || eyeMs(src) || eyeMs(dst))) {
        const bool region = call->entry != SQVFR_D3D11_COPY_RESOURCE &&
                            (call->box || call->dstX || call->dstY || call->dstZ || call->dstSub || call->srcSub);
        const char* kind = call->entry == SQVFR_D3D11_COPY_RESOURCE           ? "CopyResource"
                           : call->entry == SQVFR_D3D11_COPY_SUBRESOURCE_REGION ? "CopySubresourceRegion"
                                                                                : "CopySubresourceRegion1";
        const bool drawable = (src.bind & D3D11_BIND_SHADER_RESOURCE) &&
                              (dst.bind & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL));
        const CopyPlan plan = plan_copy(src, dst, region, settings_.copyFix, drawable);
        std::string note;
        if (plan == CopyPlan::ThroughStockFails)
            note = src.samples != dst.samples ? "the sample counts differ"
                   : region                   ? "a region of a multisampled texture: only whole ones are copied"
                                              : "the game's own sizes differ";
        else if (plan == CopyPlan::Cannot)
            note = !(src.bind & D3D11_BIND_SHADER_RESOURCE)
                       ? printf_string("the source has bind 0x%x (no shader can read it), widen the destination too",
                                       src.bind)
                       : printf_string("destination has bind 0x%x, widen it", dst.bind);
        if (plan == CopyPlan::Replace) {
            const uint32_t w = std::min(src.askedW, dst.askedW), h = std::min(src.askedH, dst.askedH);
            std::string why;
            replaced = copies_.copy_part(context, static_cast<ID3D11Resource*>(call->dst),
                                         static_cast<ID3D11Resource*>(call->src), w, h, why);
            note = replaced ? printf_string("W0 copied the eye's part 0,0 %ux%u, every sample", w, h) : why;
        }
        copy_seen(kind, src, dst, plan, replaced, note);
    }
    const double ms = ms_since(start);
    counts_.gameCopyMs += ms;
    sinceSummary_.gameCopyMs += ms;
    return replaced;
}

bool W0::on_resolve_replace(void* c, void* dstRes, uint32_t dstSub, void* srcRes, uint32_t srcSub, uint32_t format) {
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    w1_views_off(context);
    if (!dstRes || !srcRes)
        return false;
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    const CopySide src = side_of(srcRes), dst = side_of(dstRes);
    const uint32_t W = offeredW_.load(), H = offeredH_.load();
    const auto eyeMs = [&](const CopySide& s) { return s.samples > 1 && s.askedW == W && s.askedH == H; };
    if (resolveOn_) resolve_rs(dstRes, srcRes);  // (0.9.18: the resolve watch's note)
    bool replaced = false;
    if (src.texture && dst.texture && (src.widened || dst.widened || eyeMs(src))) {
        const bool drawable = (src.bind & D3D11_BIND_SHADER_RESOURCE) && (dst.bind & D3D11_BIND_RENDER_TARGET);
        const CopyPlan plan = plan_resolve(src, dst, settings_.copyFix, drawable);
        if (fenceOn_ && srcRes == sceneResource_ && dst.samples == 1)  // (0.9.17: the resolve's kind, the marker)
            fence_resolve_seen(tracker_.eye(), dstRes, format);
        std::string note;
        if (plan == CopyPlan::ThroughStockFails)
            note = "the game's own sizes or sample counts differ";
        else if (plan == CopyPlan::Cannot)
            note = !(src.bind & D3D11_BIND_SHADER_RESOURCE)
                       ? printf_string("the source has bind 0x%x (no shader can read it)", src.bind)
                       : printf_string("destination has bind 0x%x (no render target)", dst.bind);
        if (plan == CopyPlan::Replace) {
            const uint32_t w = std::min(src.askedW, dst.askedW), h = std::min(src.askedH, dst.askedH);
            const bool sceneEye = srcRes == sceneResource_ && dst.samples == 1;
            // 0.9.19 (ac_resolve_fix): the eye's scene resolved with the game's own resolve draw instead of W0's plain
            // average, which flashes alpha-to-coverage fences pale (recon: ac/fence-flicker-resolve).
            const bool fixed = sceneEye && dstSub == 0 && srcSub == 0 &&
                               resolve_fix_rs(context, tracker_.eye(), dstRes, srcRes, format, w, h);
            std::string why;
            replaced = fixed || copies_.resolve_part(context, static_cast<ID3D11Resource*>(dstRes), dstSub,
                                                     static_cast<ID3D11Resource*>(srcRes), srcSub, format, w, h, why);
            note = fixed      ? printf_string("the game's resolve draw replayed over the eye's part 0,0 %ux%u", w, h)
                   : replaced ? printf_string("W0 resolved the eye's part 0,0 %ux%u as %s, the samples averaged", w, h,
                                              format_name(format).c_str())
                              : why;
            // W4 (0.8.0): the eye's scene colour resolved by the game itself: its post's resolve this frame (the box; a
            // fixed frame's seed, resolve_w4_seed, goes first at the chain's reset).
            if (replaced && sceneEye) {
                w4_note_resolve(dstRes, format);
                const int e = tracker_.eye();
                if (upStarted_ && (e == 0 || e == 1)) {  // (0.9.11: evaluated at the post's first draw)
                    upHwTarget_[e] = dstRes;
                    upHwFrame_[e] = current_;
                    upHwFormat_[e] = static_cast<DXGI_FORMAT>(format);
                }
            }
        }
        copy_seen("ResolveSubresource", src, dst, plan, replaced, note);
    }
    const double ms = ms_since(start);
    counts_.gameCopyMs += ms;
    sinceSummary_.gameCopyMs += ms;
    return replaced;
}

// ---- The self-checks: the game's depth copies against the multisampled depth's eye part ----

bool W0::make_check_tools() {
    if (checkTried_)
        return deferred_ != nullptr;
    checkTried_ = true;
    ID3DBlob *vs = nullptr, *ms = nullptr, *flat = nullptr;
    bool ok = compile("VS", "vs_4_1", &vs) && compile("FromMs", "ps_4_1", &ms) && compile("FromFlat", "ps_4_1", &flat) &&
              SUCCEEDED(device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &checkVs_)) &&
              SUCCEEDED(device_->CreatePixelShader(ms->GetBufferPointer(), ms->GetBufferSize(), nullptr, &checkMs_)) &&
              SUCCEEDED(device_->CreatePixelShader(flat->GetBufferPointer(), flat->GetBufferSize(), nullptr, &checkFlat_)) &&
              SUCCEEDED(device_->CreateDeferredContext(0, &deferred_));
    release(vs);
    release(ms);
    release(flat);
    if (!ok) {
        release(deferred_);
        log("self-check: its shaders or deferred context couldn't be made: no depth-copy check");
    }
    return ok;
}

bool W0::check_textures() {
    if (checkA_)
        return true;
    const uint32_t W = tracker_.width(), H = tracker_.height();
    D3D11_TEXTURE2D_DESC td = {W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &checkA_)) || FAILED(device_->CreateTexture2D(&td, nullptr, &checkB_)) ||
        FAILED(device_->CreateRenderTargetView(checkA_, nullptr, &checkArtv_)) ||
        FAILED(device_->CreateRenderTargetView(checkB_, nullptr, &checkBrtv_))) {
        log("self-check: its textures couldn't be made");
        release(checkArtv_);
        release(checkBrtv_);
        release(checkA_);
        release(checkB_);
        return false;
    }
    return true;
}

// A = the widened multisampled depth `msDepth`'s sample 0 over 0,0 WxH, B = the eye-size R32F `flat` (the pass's output),
// each as grey into an RGBA16F of the mod's own (recorded on a deferred context, executed restoring the immediate
// context's state), then compared under `tag`. True when queued.
bool W0::compare_copy(ID3D11DeviceContext* context, ID3D11ShaderResourceView* msDepth, ID3D11Resource* flat,
                      const char* tag) {
    const uint32_t W = tracker_.width(), H = tracker_.height();
    if (!msDepth || !flat || !make_check_tools() || !check_textures())
        return false;
    ID3D11ShaderResourceView* flatSrv = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(device_->CreateShaderResourceView(flat, &sd, &flatSrv))) {
        log("self-check: the pass's copy can't be read by a shader (no shader-resource bind?): not compared");
        return false;
    }
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(checkVs_, nullptr, 0);
    deferred_->RSSetViewports(1, &vp);
    deferred_->OMSetRenderTargets(1, &checkArtv_, nullptr);
    deferred_->PSSetShader(checkMs_, nullptr, 0);
    deferred_->PSSetShaderResources(0, 1, &msDepth);
    deferred_->Draw(3, 0);
    deferred_->OMSetRenderTargets(1, &checkBrtv_, nullptr);
    deferred_->PSSetShader(checkFlat_, nullptr, 0);
    deferred_->PSSetShaderResources(0, 1, &flatSrv);
    deferred_->Draw(3, 0);
    ID3D11CommandList* list = nullptr;
    bool queued = false;
    if (SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list) {
        context->ExecuteCommandList(list, TRUE);  // the game's state as it was
        list->Release();
        const int32_t rect[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
        queued = sqvfr::compare_regions(host_, context, checkA_, rect, checkB_, rect, tag);
    }
    release(flatSrv);
    return queued;
}

// Right after the checked draw in eye 0 (check_before): its output against the multisampled depth's eye part.
void W0::self_check(ID3D11DeviceContext* context) {
    const bool mid = check_ == Check::Mid;
    if (mid && !selfCheckPending_)
        return;  // an ac_save dust frame alone: saved, not compared
    ID3D11Resource* copy = nullptr;
    if (boundRtv_)
        static_cast<ID3D11View*>(boundRtv_)->GetResource(&copy);
    const bool queued = copy && compare_copy(context, checkSrv_, copy, mid ? kMidTag : kPostTag);
    release(copy);
    ++selfChecks_;
    if (mid && queued) {  // its outcome waits for the grid too (grid_read, right after)
        midWaiting_ = true;
        midCompare_ = -1;
        midGrid_ = GridKind::Pending;
    }
    const char* how = !mid                     ? "drawn by its MS-dims twin"
                      : scaleDraw_             ? "measured squeezed, drawn by its sample-scale twin (ac_sample_scale)"
                      : swapped_               ? "drawn by its MS-dims twin"
                      : stretchDraw_ && stretchMeasured_ ? "measured squeezed, reading W0's stretched copy "
                                                           "(ac_depth_copy_fix, ac_stretch_measure)"
                      : stretchDraw_           ? "its shader fed the real width, reading W0's stretched copy "
                                                 "(ac_depth_copy_fix)"
                      : !unseenSwaps_.empty()  ? "its shader never seen made, reading W0's asked-size copy"
                      : !unseenDraw_           ? "W0 changed nothing it reads"
                      : settings_.unseenCopy   ? "its shader never seen made, reading the widened depth as it is (NOT "
                                                 "copied)"
                                               : "its shader never seen made, reading the widened depth as it is "
                                                 "(ac_unseen_copy 0)";
    std::string against = "the multisampled depth it reads";
    if (mid && midOwnDepth_)
        against = "W0's own read of the eye's multisampled depth (" +
                  side_text(side_of(depthResource_)) + ")";
    log(printf_string("self-check %u (scene frame %llu): the %s (eye %d, %s)%s against %s, its sample 0 at 0,0 %ux%u, both "
                      "raw depth (B / A: brightness and cell median within 0.001 of 1, best alignment 0,0): compare %s "
                      "(its \"compare %s\" line follows; expected: brightness and cell median 1.0000)",
                      selfChecks_, static_cast<unsigned long long>(sceneFramesTotal_ + 1),
                      mid ? "mid-scene depth copy (the side pass the soft particles read)" : "post's depth copy",
                      mid ? midEye_ : 0, how,
                      mid ? (" reading " + midReads_ + ",").c_str() : "", against.c_str(), tracker_.width(),
                      tracker_.height(), queued ? "queued" : "NOT queued", mid ? kMidTag : kPostTag));
}

// The negative control, right after the mid-scene check's draw and its restore: the same draw (a plain Draw: its count
// and start known) again, the game's own state as it bound it (its shader, the widened depth) but into a texture of the
// mod's own, then compared like the check: it must FAIL (the depth read squeezed), or the check can't tell. The game's
// targets are put back at once; a pass with UAVs bound isn't drawn again.
void W0::negative_control(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t start) {
    const auto frame = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    if (entry != SQVFR_D3D11_DRAW) {
        log(printf_string("self-check %u negative control (scene frame %llu): the mid-scene draw isn't a plain Draw "
                          "(entry %d): not drawn again",
                          selfChecks_, frame, entry));
        return;
    }
    const uint32_t W = tracker_.width(), H = tracker_.height();
    if (!scratch_) {
        D3D11_TEXTURE2D_DESC td = {W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &scratch_)) ||
            FAILED(device_->CreateRenderTargetView(scratch_, nullptr, &scratchRtv_))) {
            release(scratchRtv_);
            release(scratch_);
            log("self-check negative control: its texture couldn't be made");
            return;
        }
    }
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs);
    bool hasUav = false;
    for (ID3D11UnorderedAccessView*& u : uavs) {
        hasUav = hasUav || u;
        release(u);
    }
    if (!hasUav) {
        context->OMSetRenderTargets(1, &scratchRtv_, nullptr);
        context->Draw(count, start);
        context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);  // the game's, as they were
    }
    for (ID3D11RenderTargetView*& r : rtvs)
        release(r);
    release(dsv);
    if (hasUav) {
        log(printf_string("self-check %u negative control (scene frame %llu): the pass has UAVs bound: not drawn again",
                          selfChecks_, frame));
        return;
    }
    const bool queued = compare_copy(context, checkSrv_, scratch_, kNegativeTag);
    log(printf_string("self-check %u negative control (scene frame %llu): the mid-scene draw again into a texture of W0's "
                      "own, the game's shader reading the widened depth as the game bound it: compare %s (its \"compare "
                      "%s\" line follows; expected to FAIL: the depth read squeezed)",
                      selfChecks_, frame, queued ? "queued" : "NOT queued", kNegativeTag));
}

void W0::collect_results(ID3D11DeviceContext* context) {
    const auto take = [&](const char* tag, const char* what, int& outcome, bool negative) {
        SqvfrCompareResult r;
        while (sqvfr::compare_result(host_, context, tag, r)) {
            const bool same = r.brightness > 0.999 && r.brightness < 1.001 && r.cellMedian > 0.999 &&
                              r.cellMedian < 1.001 && r.dx == 0 && r.dy == 0;
            outcome = negative ? (same ? 2 : 1) : (same ? 1 : 2);
            log(printf_string("self-check result (%s): B / A (the MSAA depth's eye part): brightness %.5f, cell median "
                              "%.5f, differing %.2f%% of the cells, best alignment %d,%d -> %s",
                              what, r.brightness, r.cellMedian, r.differingPct, r.dx, r.dy,
                              negative ? (same ? "SAME (the check can't tell a squeezed copy in this picture)"
                                               : "FAIL as it must (read as the game bound it, the depth comes out "
                                                 "squeezed: the check tells)")
                                       : (same ? "PASS (the copy is the eye's own depth)"
                                               : "FAIL (the copy isn't the eye's depth at its scale)")));
        }
    };
    take(kPostTag, "post depth copy", postResult_, false);
    int mid = -1;
    take(kMidTag, "mid-scene depth copy", mid, false);
    if (mid >= 0) {
        if (midWaiting_) {
            midCompare_ = mid;
            mid_resolve();
        } else {
            midResult_ = mid;
        }
    }
    take(kNegativeTag, "mid-scene negative control", negResult_, true);
}

// The mid-scene check's outcome once its compare and its grid are both in (mod_w0_logic.h mid_outcome).
void W0::mid_resolve() {
    if (!midWaiting_ || midCompare_ < 0 || midGrid_ == GridKind::Pending)
        return;
    midWaiting_ = false;
    const int outcome = mid_outcome(midCompare_, midGrid_);
    if (outcome != midCompare_)
        log(printf_string("self-check result (mid-scene depth copy): the compare's %s set aside by the grid: %s",
                          check_word(midCompare_),
                          midGrid_ == GridKind::TooUniform
                              ? (midRetries_ < kMidMaxRetries
                                     ? "not judged (the depth is too uniform at this moment): tried again later"
                                     : "not judged (the depth is too uniform at this moment), and no tries left")
                              : "FAIL (the copy is the eye's depth squeezed)"));
    // A judgement keeps the last one judged: a "not judged" never overwrites a PASS or FAIL already had.
    if (outcome != 0 || midResult_ == 0)
        midResult_ = outcome;
    if (outcome == 0)
        mid_retry();
}

// The mid-scene check again kMidRetryFrames scene frames on (its grid couldn't judge, or its pass wasn't seen), at most
// kMidMaxRetries times a session, while no judgement was had.
void W0::mid_retry() {
    if (midResult_ != 0 || midRetries_ >= kMidMaxRetries)
        return;
    ++midRetries_;
    midRetryAt_ = sceneFramesTotal_ + 1 + kMidRetryFrames;
}

// ---- What the mid-scene depth copy's shader is fed; ac_depth_copy_fix ----

void W0::depth_copy_fix(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances) {
    if (!mid_copy_shape(entry, count, instances))
        return;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (!ps)
        return;
    const PsInfo& info = ps_info(ps);
    if ((marksSeen_ && !info.seen) || info.marked) {  // the unseen copy's or the MS-dims twin's case
        release(ps);
        return;
    }
    constexpr UINT kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    ID3D11ShaderResourceView* srvs[kSlots] = {};
    context->PSGetShaderResources(0, kSlots, srvs);
    struct Hit {
        uint32_t slot;
        Widened w;
    };
    Hit hits[8];
    uint32_t nHits = 0;
    for (uint32_t slot = 0; slot < kSlots && nHits < 8; ++slot) {
        if (!srvs[slot])
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srvs[slot]->GetDesc(&sd);
        if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMS)
            continue;
        ID3D11Resource* res = nullptr;
        srvs[slot]->GetResource(&res);
        const Widened w = widened_of(res);
        release(res);
        if (w.widened)
            hits[nHits++] = {slot, w};
    }
    const auto done = [&] {
        for (ID3D11ShaderResourceView*& v : srvs)
            release(v);
        release(ps);
    };
    if (!nHits) {
        done();
        return;
    }
    const auto it = sizeHint_.find(ps);
    const SizeHint hint = it == sizeHint_.end() ? SizeHint::Unknown : it->second;
    if (it == sizeHint_.end()) {
        if (sizeHint_.size() >= 256)
            sizeHint_.clear();
        sizeHint_[ps] = SizeHint::Unknown;
        cb_dump(context, ps,
                printf_string("the mid-scene depth copy's shape in eye %d (ac_depth_copy_fix: its constants read at the "
                              "shader's first such draw)",
                              tracker_.eye()),
                true);
    }
    if (hint != SizeHint::Real) {
        done();
        return;
    }
    // Fed the real width: the stretched copy of each widened multisampled view it reads, for this draw.
    std::string said;
    for (uint32_t i = 0; i < nHits; ++i) {
        const Hit& h = hits[i];
        AskedCopies::Outcome outcome = AskedCopies::Outcome::Skipped;
        std::string why;
        ID3D11ShaderResourceView* copy =
            copies_.get(context, srvs[h.slot], h.w.askedW, h.w.askedH, outcome, why, h.w.w, h.w.h);
        if (!copy) {
            said += printf_string("%st%u NOT stretched (%s)", said.empty() ? "" : ", ", h.slot, why.c_str());
            continue;
        }
        stretchCopies_ += outcome == AskedCopies::Outcome::Copied ? 1 : 0;
        context->PSSetShaderResources(h.slot, 1, &copy);
        unseenSwaps_.push_back({h.slot, srvs[h.slot], copy});  // put back in on_draw_after (restore_unseen)
        srvs[h.slot] = nullptr;
        stretchDraw_ = true;
        said += printf_string("%st%u (%s x%u, the eye's %ux%u stretched over %ux%u)", said.empty() ? "" : ", ", h.slot,
                              format_name(h.w.format).c_str(), h.w.samples, h.w.askedW, h.w.askedH, h.w.w, h.w.h);
    }
    stretchDraws_ += stretchDraw_ ? 1 : 0;
    if (std::find(fixSaid_.begin(), fixSaid_.end(), ps) == fixSaid_.end() && fixSaid_.size() < kSaidMax) {
        fixSaid_.push_back(ps);
        log(printf_string("mid-scene depth copy fix (ac_depth_copy_fix 1, ac_stretch_measure 0): pixel shader %p in %s: "
                          "path STRETCH active "
                          "(its constants hold the real width): %s",
                          static_cast<const void*>(ps), pass_kind().c_str(), said.c_str()));
    }
    done();
}

void W0::cb_dump(ID3D11DeviceContext* context, ID3D11PixelShader* ps, const std::string& label, bool forFix,
                 ID3D11VertexShader* vsGiven) {
    if (dumps_.size() >= 16)
        return;
    CbDump d;
    d.ps = ps;
    d.forFix = forFix;
    d.frame = current_;
    d.label = label;
    d.sceneFrame = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    const Widened& wide = depthWide_.widened ? depthWide_ : sceneWide_;
    d.realW = wide.w;
    d.askedW = wide.askedW;
    d.realH = wide.h;
    d.askedH = wide.askedH;
    ID3D11VertexShader* vs = vsGiven;
    if (vs)
        vs->AddRef();
    else
        context->VSGetShader(&vs, nullptr, nullptr);
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))))
        c1 = nullptr;
    uint32_t slots = 0;
    for (int stage = 0; stage < 2; ++stage) {
        ID3D11Buffer* cbs[14] = {};
        UINT first[14] = {}, num[14] = {};
        if (c1)
            stage == 0 ? c1->PSGetConstantBuffers1(0, 14, cbs, first, num) : c1->VSGetConstantBuffers1(0, 14, cbs, first, num);
        else
            stage == 0 ? context->PSGetConstantBuffers(0, 14, cbs) : context->VSGetConstantBuffers(0, 14, cbs);
        for (uint32_t i = 0; i < 14; ++i) {
            if (!cbs[i])
                continue;
            D3D11_BUFFER_DESC bd = {};
            cbs[i]->GetDesc(&bd);
            D3D11_BUFFER_DESC sd = {};
            sd.ByteWidth = bd.ByteWidth;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (bd.ByteWidth && SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &d.staging[stage][i])) && d.staging[stage][i]) {
                context->CopyResource(d.staging[stage][i], cbs[i]);  // the whole buffer (read back frames later)
                d.bytes[stage][i] = bd.ByteWidth;
                d.first[stage][i] = first[i] * 16;
                d.count[stage][i] = num[i] * 16;
                ++slots;
            }
            release(cbs[i]);
        }
    }
    release(c1);
    std::string marks = "none bound";
    if (ps) {
        const PsInfo& info = ps_info(ps);
        marks = printf_string("%p (seen %s, MS-dims mark %s)", static_cast<const void*>(ps), info.seen ? "yes" : "NO",
                              info.marked ? "yes" : "no");
    }
    PsInfo psCopy = ps ? ps_info(ps) : PsInfo();
    VsInfo vsCopy = vs ? vs_info(vs) : VsInfo();
    const std::string names = shader_names(ps ? &psCopy : nullptr, vs ? &vsCopy : nullptr);
    D3D11_VIEWPORT vp[2] = {};
    UINT nvp = 2;
    context->RSGetViewports(&nvp, vp);
    D3D11_RECT sc[2] = {};
    UINT nsc = 2;
    context->RSGetScissorRects(&nsc, sc);
    ID3D11RasterizerState* rs = nullptr;
    context->RSGetState(&rs);
    D3D11_RASTERIZER_DESC rd = {};
    if (rs)
        rs->GetDesc(&rd);
    release(rs);
    const std::string scissor = !rd.ScissorEnable ? std::string("off")
                                : nsc ? printf_string("%ld,%ld..%ld,%ld", sc[0].left, sc[0].top, sc[0].right, sc[0].bottom)
                                      : std::string("on, none set");
    d.head = printf_string("%s (scene frame %llu, %s): pixel shader %s, %s, viewport %s, scissor %s", label.c_str(),
                           static_cast<unsigned long long>(sceneFramesTotal_ + 1), pass_kind().c_str(), marks.c_str(),
                           names.c_str(),
                           nvp ? printf_string("%g,%g %gx%g", vp[0].TopLeftX, vp[0].TopLeftY, vp[0].Width, vp[0].Height)
                                         .c_str()
                               : "none",
                           scissor.c_str());
    // Both stages' shader resources, now (one line a stage; eight a line at most).
    for (int stage = 0; stage < 2; ++stage) {
        constexpr UINT kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
        ID3D11ShaderResourceView* srvs[kSlots] = {};
        stage == 0 ? context->PSGetShaderResources(0, kSlots, srvs) : context->VSGetShaderResources(0, kSlots, srvs);
        std::string list;
        uint32_t inLine = 0, lines = 0;
        for (uint32_t slot = 0; slot < kSlots; ++slot) {
            ID3D11ShaderResourceView* srv = srvs[slot];
            if (!srv)
                continue;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            srv->GetDesc(&sd);
            ID3D11Resource* res = nullptr;
            srv->GetResource(&res);
            const CopySide side = side_of(res);
            release(res);
            const bool ms = sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS ||
                            sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
            list += printf_string("%st%u %s%s view of %s%s", list.empty() ? "" : ", ", slot, format_name(sd.Format).c_str(),
                                  ms ? " MS" : "", side_text(side).c_str(),
                                  side.widened ? printf_string(" asked %ux%u", side.askedW, side.askedH).c_str() : "");
            if (++inLine == 8) {
                log(printf_string("cb dump %s (scene frame %llu): %s shader resources%s: %s", label.c_str(),
                                  static_cast<unsigned long long>(sceneFramesTotal_ + 1), stage ? "VS" : "PS",
                                  lines ? " (more)" : "", list.c_str()));
                list.clear();
                inLine = 0;
                ++lines;
            }
            release(srvs[slot]);
        }
        if (!list.empty() || !lines)
            log(printf_string("cb dump %s (scene frame %llu): %s shader resources%s: %s", label.c_str(),
                              static_cast<unsigned long long>(sceneFramesTotal_ + 1), stage ? "VS" : "PS",
                              lines ? " (more)" : "", list.empty() ? "none bound" : list.c_str()));
    }
    release(vs);
    if (!slots) {
        log(d.head + ": no constant buffer bound in either stage");
        if (forFix)
            sizeHint_[ps] = SizeHint::None;
        return;
    }
    dumps_.push_back(d);
}

void W0::read_dumps(ID3D11DeviceContext* context) {
    for (auto it = dumps_.begin(); it != dumps_.end();) {
        CbDump& d = *it;
        if (current_ < d.frame + 2) {
            ++it;
            continue;
        }
        // Every slot's copy done (the GPU runs them in order: the last one done, all are), else later.
        D3D11_MAPPED_SUBRESOURCE m[2][14] = {};
        bool waiting = false, failed = false;
        for (int stage = 0; stage < 2 && !waiting; ++stage)
            for (int i = 0; i < 14 && !waiting; ++i) {
                if (!d.staging[stage][i])
                    continue;
                const HRESULT hr =
                    context->Map(d.staging[stage][i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m[stage][i]);
                if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                    waiting = true;
                    m[stage][i].pData = nullptr;
                } else if (FAILED(hr) || !m[stage][i].pData) {
                    failed = true;
                    m[stage][i].pData = nullptr;
                }
            }
        if (waiting) {
            for (int stage = 0; stage < 2; ++stage)
                for (int i = 0; i < 14; ++i)
                    if (d.staging[stage][i] && m[stage][i].pData) {
                        context->Unmap(d.staging[stage][i], 0);
                        m[stage][i].pData = nullptr;
                    }
            if (current_ < d.frame + kReadGiveUp) {
                ++it;
                continue;
            }
            failed = true;
        }
        const SizeSet sizes = {d.realW, d.askedW, d.realH, d.askedH};
        SizeHint hint = SizeHint::None;
        bool anyRead = false, anyFlag = false;
        log(printf_string("%s (real %ux%u, asked %ux%u): its constant buffers follow, one line each (the first 64 bytes "
                          "bound, as floats then int32s; size-like values flagged)",
                          d.head.c_str(), d.realW, d.realH, d.askedW, d.askedH));
        for (int stage = 0; stage < 2; ++stage)
            for (int i = 0; i < 14; ++i) {
                if (!d.staging[stage][i])
                    continue;
                if (!waiting && m[stage][i].pData) {
                    anyRead = true;
                    const uint32_t bytes = d.bytes[stage][i];
                    const uint32_t from = d.first[stage][i] < bytes ? d.first[stage][i] : 0;
                    const uint32_t range = d.count[stage][i] ? std::min(d.count[stage][i], bytes - from) : bytes - from;
                    const uint32_t n = std::min<uint32_t>(16, range / 4);
                    uint32_t w[16] = {};
                    std::memcpy(w, static_cast<const uint8_t*>(m[stage][i].pData) + from, n * 4);
                    context->Unmap(d.staging[stage][i], 0);
                    float f[16] = {};
                    std::memcpy(f, w, sizeof(f));
                    std::string floats, ints;
                    for (uint32_t k = 0; k < n; ++k) {
                        floats += printf_string("%s%g", k ? " " : "", f[k]);
                        ints += printf_string("%s%d", k ? " " : "", static_cast<int32_t>(w[k]));
                    }
                    std::string flags = flag_values(w, n, from, sizes);
                    if (flags.size() > 600)
                        flags = flags.substr(0, 600) + " ...";
                    anyFlag = anyFlag || !flags.empty();
                    log(printf_string("cb dump %s (scene frame %llu): %s cb slot %d (%u bytes%s): f %s | i %s; %s",
                                      d.label.c_str(), d.sceneFrame, stage ? "VS" : "PS", i, bytes,
                                      from || range != bytes ? printf_string(", bound +%u..+%u", from, from + range).c_str()
                                                             : "",
                                      floats.c_str(), ints.c_str(),
                                      flags.empty() ? "no size-like value" : ("flags: " + flags).c_str()));
                    if (stage == 0) {  // 0.3.5's trigger (ac_stretch_measure 0): the pixel stage's widths as floats
                        std::string text;
                        const SizeHint h = flag_sizes(f, n, from, d.realW, d.askedW, text);
                        if (h == SizeHint::Real || (h == SizeHint::Asked && hint != SizeHint::Real))
                            hint = h;
                    }
                }
                release(d.staging[stage][i]);
            }
        if (failed && !anyRead) {
            log(d.head + ": its constant buffers couldn't be read back");
            if (d.forFix)
                sizeHint_[d.ps] = SizeHint::None;
        } else {
            if (!anyFlag)
                log(printf_string("cb dump %s: no size-like value in the first 64 bytes of any bound buffer of either "
                                  "stage (real width %u, asked %u)",
                                  d.label.c_str(), d.realW, d.askedW));
            if (d.forFix) {
                sizeHint_[d.ps] = hint;
                log(printf_string("mid-scene depth copy fix (ac_depth_copy_fix 1, ac_stretch_measure 0): pixel shader "
                                  "%p's constants hold %s: path %s",
                                  d.ps, size_hint_name(hint),
                                  hint == SizeHint::Real    ? "STRETCH (its draws read W0's stretched copy of the eye's part)"
                                  : hint == SizeHint::Asked ? "none needed (it reads the eye's part as it is)"
                                                            : "none (no width found: left as it is)"));
            }
        }
        it = dumps_.erase(it);
    }
}

void W0::grid_read(ID3D11DeviceContext* context) {
    const bool forCheck = selfCheckPending_ && midWaiting_ && midGrid_ == GridKind::Pending;
    const auto fail = [&](const char* why) {
        log(printf_string("self-check grid (scene frame %llu): %s: no contrast or squeeze judgement",
                          static_cast<unsigned long long>(sceneFramesTotal_ + 1), why));
        if (forCheck) {
            midGrid_ = GridKind::Unknown;
            mid_resolve();
        }
    };
    const uint32_t W = tracker_.width(), H = tracker_.height();
    if (!midOwnDepth_ || !checkSrv_ || !depthWide_.widened) {
        fail("A isn't W0's own read of the eye's widened depth");
        return;
    }
    if (grids_.size() >= 8 || !make_check_tools())
        return fail("its tools or its queue");
    const uint32_t gw = std::min(W, kGridMaxW), gh = std::min(H, kGridMaxH);
    if (!gridTried_) {
        gridTried_ = true;
        ID3DBlob* code = nullptr;
        D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_TEXTURE2D_DESC td = {gw, gh, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET, 0, 0};
        if (!compile("GridPoint", "ps_4_1", &code) ||
            FAILED(device_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &gridPs_)) ||
            FAILED(device_->CreateBuffer(&bd, nullptr, &gridCb_)) ||
            FAILED(device_->CreateTexture2D(&td, nullptr, &gridTex_)) ||
            FAILED(device_->CreateRenderTargetView(gridTex_, nullptr, &gridRtv_))) {
            release(gridRtv_);
            release(gridTex_);
            release(gridCb_);
            release(gridPs_);
        }
        release(code);
    }
    D3D11_TEXTURE2D_DESC have = {};
    if (gridTex_)
        gridTex_->GetDesc(&have);
    if (!gridPs_ || have.Width != gw || have.Height != gh)
        return fail("its shader or texture couldn't be made (or the eye's size changed)");
    ID3D11Resource* copy = nullptr;
    if (boundRtv_)
        static_cast<ID3D11View*>(boundRtv_)->GetResource(&copy);
    ID3D11ShaderResourceView* flatSrv = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    const bool viewOk = copy && SUCCEEDED(device_->CreateShaderResourceView(copy, &sd, &flatSrv));
    release(copy);
    if (!viewOk)
        return fail("the pass's copy can't be read by a shader");
    const float k[4] = {static_cast<float>(W) / gw, static_cast<float>(H) / gh,
                        static_cast<float>(depthWide_.w) / static_cast<float>(depthWide_.askedW), static_cast<float>(W)};
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(gw), static_cast<float>(gh), 0, 1};
    deferred_->UpdateSubresource(gridCb_, 0, nullptr, k, 0, 0);
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(checkVs_, nullptr, 0);
    deferred_->RSSetViewports(1, &vp);
    deferred_->OMSetRenderTargets(1, &gridRtv_, nullptr);
    deferred_->PSSetShader(gridPs_, nullptr, 0);
    ID3D11ShaderResourceView* views[2] = {checkSrv_, flatSrv};
    deferred_->PSSetShaderResources(0, 2, views);
    deferred_->PSSetConstantBuffers(0, 1, &gridCb_);
    deferred_->Draw(3, 0);
    ID3D11CommandList* list = nullptr;
    const bool recorded = SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list;
    release(flatSrv);
    if (!recorded)
        return fail("its command list couldn't be made");
    context->ExecuteCommandList(list, TRUE);  // the game's state as it was
    list->Release();
    GridRead g;
    D3D11_TEXTURE2D_DESC st = have;
    st.Usage = D3D11_USAGE_STAGING;
    st.BindFlags = 0;
    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateTexture2D(&st, nullptr, &g.staging)) || !g.staging)
        return fail("its read-back texture couldn't be made");
    context->CopyResource(g.staging, gridTex_);
    g.w = gw;
    g.h = gh;
    g.frame = current_;
    g.check = forCheck;
    g.checkNo = selfChecks_;
    g.realW = depthWide_.w;
    g.askedW = depthWide_.askedW;
    g.sceneFrame = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    grids_.push_back(g);
}

void W0::read_grids(ID3D11DeviceContext* context) {
    for (auto it = grids_.begin(); it != grids_.end();) {
        GridRead& g = *it;
        if (current_ < g.frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(g.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < g.frame + kReadGiveUp) {
            ++it;
            continue;
        }
        GridVerdict v;
        const std::string who = g.check ? printf_string("self-check %u grid (scene frame %llu)", g.checkNo, g.sceneFrame)
                                        : printf_string("ac_save grid (scene frame %llu)", g.sceneFrame);
        if (hr == S_OK && m.pData) {
            std::vector<GridPoint> points(static_cast<size_t>(g.w) * g.h);
            for (uint32_t y = 0; y < g.h; ++y)
                std::memcpy(points.data() + static_cast<size_t>(y) * g.w,
                            static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
                            static_cast<size_t>(g.w) * sizeof(GridPoint));
            context->Unmap(g.staging, 0);
            v = grid_verdict(points.data(), points.size(), g.realW, g.askedW);
            log(printf_string("%s: the mid-scene depth copy (B) against the eye's depth (A), %ux%u points: %s", who.c_str(),
                              g.w, g.h, grid_text(v).c_str()));
        } else {
            log(who + ": couldn't be read back");
        }
        if (g.check && midWaiting_ && midGrid_ == GridKind::Pending) {
            midGrid_ = v.kind;
            mid_resolve();
        }
        release(g.staging);
        it = grids_.erase(it);
    }
}

// ---- Eye 0's final, saved (ac_save) ----

void W0::eye0_final_done(ID3D11DeviceContext* context) {
    if (!settings_.save || !finalResource_)
        return;
    const uint64_t n = sceneFramesTotal_ + 1;
    if (std::find(saveAt_.begin(), saveAt_.end(), n) == saveAt_.end() && !is_dust_frame(n))
        return;
    if (w2Settings_.on && !is_dust_frame(n))
        return;  // (W2 saves the eye's final with its focus picture at these frames)
    const int32_t rect[4] = {0, 0, static_cast<int32_t>(tracker_.width()), static_cast<int32_t>(tracker_.height())};
    const std::string tag = printf_string("ac-W0-final-eye0-scene-frame%llu", static_cast<unsigned long long>(n));
    const bool ok = sqvfr::save_region(host_, context, finalResource_, rect, tag.c_str());
    log(printf_string("ac_save: eye 0's final at scene frame %llu %s (the \"save\" line names the file, in the captures "
                      "folder)",
                      static_cast<unsigned long long>(n), ok ? "queued" : "NOT queued"));
}

// ---- cbCamera ----

void W0::camera_copy(ID3D11DeviceContext* context) {
    ID3D11Buffer* cb = nullptr;
    context->VSGetConstantBuffers(0, 1, &cb);
    if (!cb)
        return;
    D3D11_BUFFER_DESC d = {};
    cb->GetDesc(&d);
    if (d.ByteWidth == kCameraBytes && (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
        D3D11_BUFFER_DESC sd = {};
        sd.ByteWidth = kCameraBytes;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        CameraRead r;
        if (SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &r.staging)) && r.staging) {
            context->CopyResource(r.staging, cb);
            r.frame = current_;
            cameraReads_.push_back(r);
        }
    }
    cb->Release();
}

void W0::read_cameras(ID3D11DeviceContext* context) {
    for (auto it = cameraReads_.begin(); it != cameraReads_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(it->staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == S_OK && m.pData) {
            const auto* b = static_cast<const uint8_t*>(m.pData);
            const bool first = !cameraRead_;
            std::memcpy(cameraScreen_, b + kScreenOffset, sizeof(cameraScreen_));
            std::memcpy(&cameraNearFar_[0], b + kNearOffset, 4);
            std::memcpy(&cameraNearFar_[1], b + kFarOffset, 4);
            std::memcpy(cameraAlt_, b + kAltOffset, sizeof(cameraAlt_));
            std::memcpy(cameraProj_, b + 64, sizeof(cameraProj_));  // ksProjection_base's first eight floats
            cameraProjRead_ = true;
            context->Unmap(it->staging, 0);
            cameraRead_ = true;
            if (first)
                log(printf_string("cbCamera (eye 0, frame %llu): screen (+224) %gx%g (%s the offered %ux%u), near/far "
                                  "(+208/+212) %g / %g, +304..+316 %g %g %g %g",
                                  static_cast<unsigned long long>(it->frame), cameraScreen_[0], cameraScreen_[1],
                                  cameraScreen_[0] == static_cast<float>(offeredW_.load()) &&
                                          cameraScreen_[1] == static_cast<float>(offeredH_.load())
                                      ? "="
                                      : "NOT",
                                  offeredW_.load(), offeredH_.load(), cameraNearFar_[0], cameraNearFar_[1], cameraAlt_[0],
                                  cameraAlt_[1], cameraAlt_[2], cameraAlt_[3]));
        } else if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < it->frame + kCameraGiveUp) {
            ++it;
            continue;
        }
        release(it->staging);
        it = cameraReads_.erase(it);
    }
}

// ---- The probe's view ----

std::string W0::pass_note() const {
    const int e = tracker_.eye();
    if (e < 0)
        return "[no eye]";
    if (tracker_.phase() == Phase::Post)
        return printf_string("[post eye %d]", e);
    if (boundKind_ == BindKind::Scene)
        return printf_string("[scene eye %d group %u]", e, tracker_.group());
    return printf_string("[side eye %d after group %u]", e, tracker_.group());
}

std::string W0::frame_note(uint64_t frame) const {
    const FrameResult& r = tracker_.last();
    if (r.index == 0 || frame + 1 < current_)
        return "the tracker: not finished";
    if (!r.hadSpan)
        return "the tracker saw no eye span";
    std::string eyes;
    for (uint32_t e = 0; e < r.kept(); ++e) {
        const EyeRun& x = r.run[e];
        eyes += printf_string("%seye %u %s: %u scene groups, %u expected", e ? "; " : "", e, outcome_name(x.outcome),
                              x.groups, x.expected);
    }
    return printf_string("the tracker: %s; %s", tracker_.shape_text().c_str(), eyes.c_str());
}

}  // namespace acmod
