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
#include "mod_w0_internal.h"

namespace acmod {

using namespace w0_impl;

namespace {

constexpr uint64_t kVerdictAt = 600;            // scene frames of a session before its verdict line

uint64_t count(const SqvfrHost* h, int32_t what) {
    return h && h->size >= offsetof(SqvfrHost, multi_view_shaders_count) + sizeof(void*) && h->multi_view_shaders_count
               ? h->multi_view_shaders_count(what)
               : 0;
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
    otherScaleSaid_.clear();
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

}  // namespace acmod
