// The public calls: the debug image, live eyes and geometry for a frame, tests' switches.
#include "engine/multiview/api_debug.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull.h"
#include "engine/multiview/focus_cull_passes.h"
#include "engine/multiview/post_chain.h"
#include "engine/multiview/display_tail.h"
#include "engine/multiview/focus_aa.h"
#include "engine/multiview/focus_aa_jitter.h"
#include "engine/multiview/focus_aa_jobs.h"
#include "engine/multiview/slice1_fresh.h"
#include "engine/multiview/final_pass.h"
#include "engine/multiview/deferred_capture.h"
#include "engine/multiview/deferred_camera.h"
#include "engine/multiview/deferred_submit.h"
#include "engine/multiview/focus_frame.h"
#include "engine/multiview/frame.h"

namespace simqvfr::mv12 {

bool debug_image(ID3D12Resource*& image, D3D12_RESOURCE_STATES& state) {
    const bool fallback = post_fallback();  // (the debug mode's view; never the post path's)
    const bool fromFinal =
        !opts.debugImage && (opts.stages & kStagePost) && !fallback;  // the game's final output, not the debug view
    if ((!opts.debugImage && !fromFinal && !fallback) || !device || !queue || !debug.copies.load() || !is_active())
        return false;
    // (no copy for over two frames: the source stopped, e.g. a menu without the passes: the eyes alone, never an old
    // focus image)
    // (the post path: only a source shown by the gate; a passing hold within it is the gate's, the chain off)
    // (focus textures waiting for their first hand-back: the last good image kept as long as that wait lasts, ended by
    // the hand-back or comp_frame's refusal)
    const bool compHold = frames.load() <= compHeldFrame.load(std::memory_order_relaxed) + 1;
    const bool stale = compHold && !compOldHand.load(std::memory_order_relaxed)
                           ? false
                           : frames.load() > debug.copyFrame.load() + (compHold ? kCompHoldFrames : 2);
    const bool notShown = msaaFocusOff.load(std::memory_order_relaxed) ||
                          (fromFinal && (post.from.load() == static_cast<int>(FocusFrom::kNone) ||
                                         (opts.postChain && post.held.load()) || post_blocked()));
    if (!focus_ready() || stale || notShown) {
        bump(
            kFramesHeld);  // (half the scene drawn into the focus views, or last frame's post not whole: the eyes alone)
        return false;
    }
    std::lock_guard<std::mutex> compose(debug.composeLock);  // (the game's threads never take this one)
    ComPtr<ID3D12Resource> raw;
    DXGI_FORMAT format;
    uint32_t w, h;
    Geometry drawn;
    {
        std::lock_guard<std::mutex> lock(debug.rawLock);
        raw = debug.raw;
        format = debug.rawFormat;
        w = debug.w;
        h = debug.h;
        drawn = debug.rawGeometry;
    }
    const uint64_t serial = debug.copies.load();  // (the copies recorded up to now: this image's)
    const uint64_t gameFrame = debug.copyGameFrame.load();  // (the game's frame it was drawn in: frame generation's)
    if (!raw || !w || !h || !debug_setup()) return false;
    Own own;
    {  // focus_aa's deferred list wrote `raw`: on the session's queue it runs before this; on another, waited for
        std::lock_guard<std::mutex> lock(deferredLastLock);
        // (this frame's only; never across devices: a new session's queue can't wait on the old device's fence)
        // (the layer calls frame() at xrEndFrame before it asks for the image: the frame just closed, or this one)
        const uint64_t now = frames.load(std::memory_order_relaxed);
        if (deferredLastFence && deferredLastQueue && (deferredLastFrame + 1 == now || deferredLastFrame == now) &&
            deferredLastDevice == device.Get()) {
            const bool other = deferredLastQueue != queue.Get();
            deferredImageMatched.fetch_add(1, std::memory_order_relaxed);
            if (other) {
                queue->Wait(deferredLastFence.Get(), deferredLastValue);
                deferredImageWaits.fetch_add(1, std::memory_order_relaxed);
            }
            static std::atomic<int> queueSaid{-1};
            if (queueSaid.exchange(other ? 1 : 0) != (other ? 1 : 0))
                logf("d3d12 multiview: focus aa: the deferred list runs on %s",
                     other ? "another queue than the session's: the focus image waits for its fence"
                           : "the session's queue: the focus image's copy follows it in order");
        }
    }
    // The allocator of three compositions ago: wait for its work (long done at any frame rate), outside every lock the
    // game's threads take.
    const uint64_t n = debug.fenceValue;
    if (n >= 3 && debug.fence->GetCompletedValue() < n - 2) debug.fence->SetEventOnCompletion(n - 2, nullptr);
    // The image in the submitted swap chain image's own format: the compositor reads it by the rule it reads the eyes
    // by (compose_read_format), so a new format next build changes both together. The game's final output is copied
    // into it byte for byte (the bytes its final pass wrote through its own view); the debug view is written through a
    // UAV of that format's group (display-encoded bytes, as a swap chain holds) and copied in.
    const auto chain = static_cast<DXGI_FORMAT>(post.chainFormat.load());
    DXGI_FORMAT group, write, rawGroup, rawWrite;
    const bool known = focus_image_formats(chain, group, write);
    focus_image_formats(format, rawGroup, rawWrite);
    const bool byteCopy = fromFinal && known && (format == chain || rawGroup == group);
    bool storable = true;
    if (!byteCopy) {
        std::lock_guard<std::mutex> lock(post.lock);
        storable = uav_storable(write);
    }
    // (no chain known, or a debug view the adapter can't store in the chain's group: our R8G8B8A8_UNORM, typed)
    const DXGI_FORMAT imageFormat = known && (byteCopy || storable) ? chain : DXGI_FORMAT_R8G8B8A8_UNORM;
    const DXGI_FORMAT stageFormat = known && storable ? write : DXGI_FORMAT_R8G8B8A8_UNORM;
    // (a texture of another size or format is replaced once the new one is made: kept till then, a size change back
    // finds it as it was)
    const bool imageFits = debug.image && debug.image->GetDesc().Width == w && debug.image->GetDesc().Height == h &&
                           debug.image->GetDesc().Format == imageFormat;
    const bool stageFits =
        byteCopy || (debug.stage && debug.stage->GetDesc().Width == w && debug.stage->GetDesc().Height == h &&
                     debug.stage->GetDesc().Format == stageFormat);
    const int sayKey = static_cast<int>(imageFormat) * 2 + (byteCopy ? 1 : 0);
    if (post.imageSaid.exchange(sayKey) != sayKey) {
        DXGI_FORMAT finalView;
        {
            std::lock_guard<std::mutex> lock(post.finalLock);
            finalView = post.finalView;
        }
        logf(
            "d3d12 multiview: post: focus image handed as fmt %d (the submitted image's fmt %d; the game's final view "
            "fmt %d; the source fmt %d): %s",
            static_cast<int>(imageFormat), static_cast<int>(chain), static_cast<int>(finalView),
            static_cast<int>(format),
            !known     ? "no submitted colour chain known: typed, read as it is"
            : byteCopy ? "the final pass's bytes copied as they are: read by the compositor as the eyes are"
            : storable
                ? "written through a UAV of its group, then copied: read by the compositor as the eyes are"
                : "the adapter can't store the chain's group through a UAV: typed R8G8B8A8_UNORM, read as it is");
    }
    if (!imageFits) {
        if (!focus_make_due(kMakeImage)) return false;
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                    0,
                                    w,
                                    h,
                                    1,
                                    1,
                                    imageFormat,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> made;
        bool past = false;
        if (const HRESULT hr = focus_make(kVramDebugImage, d, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, made, &past);
            hr != S_OK) {
            focus_make_failed(kMakeImage, hr, w, h);
            return false;
        }
        focus_make_ok(kMakeImage, w, h);
        if (debug.image) {  // (a live focus size change: the old one let go once the compositor is done with it)
            const D3D12_RESOURCE_DESC was = debug.image->GetDesc();
            static std::atomic<uint32_t> remadeSaid{0};
            if ((was.Width != w || was.Height != h) && remadeSaid.fetch_add(1) < 32)
                logf(
                    "d3d12 multiview: focus image: %ux%u made for the new focus size (was %llux%u), past the guard: "
                    "%s",
                    w, h, static_cast<unsigned long long>(was.Width), was.Height, past ? "yes" : "no");
        }
        bury(std::move(debug.image));  // (the compositor may still read it this frame)
        debug.image = std::move(made);
        debug.image->SetName(L"sim-qvfr focus image");
        log_line(fromFinal ? "d3d12 multiview: post: composing the focus views from the game's final output (slice 1, "
                             "after its post: as it is)"
                           : "d3d12 multiview: debug: composing the focus views from the game's scene colour (slice 1, "
                             "before its post; tonemapped by us)");
    }
    if (!stageFits) {
        if (!focus_make_due(kMakeStage)) return false;
        D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, stageFormat, {1, 0}};
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> made;
        if (const HRESULT hr = focus_make(kVramDebugImage, d, D3D12_RESOURCE_STATE_COPY_SOURCE, made, nullptr);
            hr != S_OK) {
            focus_make_failed(kMakeStage, hr, w, h);
            return false;
        }
        focus_make_ok(kMakeStage, w, h);
        bury(std::move(debug.stage));
        debug.stage = std::move(made);
        debug.stage->SetName(L"sim-qvfr focus image stage");
    }
    ID3D12CommandAllocator* a = debug.allocators[n % 3].Get();
    a->Reset();
    debug.list->Reset(a, debug.pso.Get());
    // (the source of the copy into the image: the raw copy itself, or the stage our shader wrote)
    ID3D12Resource* from = byteCopy ? raw.Get() : debug.stage.Get();
    if (!byteCopy) {
        const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE hd = debug.heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = readable(format);
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Texture2D.MipLevels = 1;
        srvOriginal(device.Get(), raw.Get(), &s, hd);
        hd.ptr += step;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = stageFormat;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        uavOriginal(device.Get(), debug.stage.Get(), nullptr, &u, hd);
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Transition = {raw.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        b[1].Transition = {debug.stage.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        barrierOriginal(debug.list.Get(), 2, b);
        ID3D12DescriptorHeap* heaps[] = {debug.heap.Get()};
        debug.list->SetDescriptorHeaps(1, heaps);
        debug.list->SetComputeRootSignature(debug.root.Get());
        debug.list->SetComputeRootDescriptorTable(0, debug.heap->GetGPUDescriptorHandleForHeapStart());
        debug.list->SetComputeRoot32BitConstant(1, fromFinal ? 1u : 0u, 0);
        debug.list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrierOriginal(debug.list.Get(), 2, b);
    }
    {
        D3D12_RESOURCE_BARRIER b[2] = {};
        UINT nb = 0;
        b[nb++].Transition = {debug.image.Get(), 0, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
                              D3D12_RESOURCE_STATE_COPY_DEST};
        if (byteCopy)
            b[nb++].Transition = {raw.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        barrierOriginal(debug.list.Get(), nb, b);
        D3D12_TEXTURE_COPY_LOCATION dst{debug.image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const D3D12_BOX box{0, 0, 0, w, h, 1};  // (the focus views at the source's top left)
        debug.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        for (UINT i = 0; i < nb; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        barrierOriginal(debug.list.Get(), nb, b);
    }
    // The check with the image as handed (any source but the final pass's, checked on its own list).
    std::shared_ptr<Probe> checked;
    if (opts.check && post.from.load(std::memory_order_relaxed) != static_cast<int>(FocusFrom::kFinalPass))
        check_on_image(debug.list.Get(), debug.image.Get(), drawn, checked);
    debug.list->Close();
    ID3D12CommandList* run[] = {debug.list.Get()};
    queue->ExecuteCommandLists(1, run);
    queue->Signal(debug.fence.Get(), ++debug.fenceValue);
    if (checked) {
        checked->fence = debug.fence.Get();
        checked->value.store(debug.fenceValue, std::memory_order_release);
    }
    image = debug.image.Get();
    state = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    {
        std::lock_guard<std::mutex> lock(debug.rawLock);
        debug.imageGeometry = drawn;
        debug.imageGeometryKnown = true;
        debug.imageSerial = serial;
    }
    if (++debug.composed == 1) logf("d3d12 multiview: debug: first focus image composed (%ux%u)", w, h);
    d3d12_vectors::set_queue(queue.Get());
    fg_image(gameFrame);
    return true;
}

void eye_tangents(const float (&tan)[2][4]) {
    AcquireSRWLockExclusive(&tangentLock);
    std::memcpy(eyeTan, tan, sizeof(eyeTan));
    eyeTanKnown = true;
    ReleaseSRWLockExclusive(&tangentLock);
}

uint64_t debug_serial() {
    std::lock_guard<std::mutex> lock(debug.rawLock);
    return debug.imageSerial;
}

bool debug_geometry(Geometry& out) {
    std::lock_guard<std::mutex> lock(debug.rawLock);
    if (!debug.imageGeometryKnown) return false;
    out = debug.imageGeometry;
    return true;
}

bool set_eye_region(double shareX, double shareY, bool modHold) {
    if (!opts.liveEyes) {
        static std::atomic<bool> saidOff{false};
        if ((shareX < kLiveEyeFullShare || shareY < kLiveEyeFullShare) && !saidOff.exchange(true))
            logf(
                "d3d12 multiview: live eyes: held at the launch size (asked %.0f%% x %.0f%%): the key is off "
                "(ace_multiview_live_eyes=0) or the mod didn't opt in",
                shareX * 100, shareY * 100);
        return false;
    }
    const float x = static_cast<float>(std::isfinite(shareX) ? std::clamp(shareX, kLiveEyeMinShare, 1.0) : 1.0);
    const float y = static_cast<float>(std::isfinite(shareY) ? std::clamp(shareY, kLiveEyeMinShare, 1.0) : x);
    uint32_t lo = 0, hi = 0;
    std::memcpy(&lo, &x, sizeof(x));
    std::memcpy(&hi, &y, sizeof(y));
    liveAsked.store(lo | static_cast<uint64_t>(hi) << 32, std::memory_order_relaxed);
    liveModHold.store(modHold, std::memory_order_relaxed);
    if (!modHold && (x < kLiveEyeFullShare || y < kLiveEyeFullShare) && !liveArmed.exchange(true))
        logf(
            "d3d12 multiview: live eyes: armed by the first live request (%.0f%% x %.0f%%, not held by the mod): the "
            "per-list and per-call work starts now (none ran before)",
            x * 100.0, y * 100.0);
    return !modHold;
}
void live_arm_for_tests(bool on) {
    liveArmed.store(on);
}
void live_work_counts(uint64_t& latches, uint64_t& indirectLooks) {
    latches = liveLatches.load(std::memory_order_relaxed);
    indirectLooks = liveIndirectLooks.load(std::memory_order_relaxed);
}
void live_order_old_for_tests(bool on) {
    liveOrderOld.store(on);
}
void focus_too_small_old_for_tests(bool on) {
    compTooSmallOld.store(on);
}
void focus_textures_refuse_for_tests(const char* why) {
    comp_refuse(why, compNow.get());
}
LiveEyesState live_eyes_state() {
    AcquireSRWLockShared(&liveStateLock);
    LiveEyesState st = liveState;
    ReleaseSRWLockShared(&liveStateLock);
    st.offered = opts.liveEyes;
    return st;
}
bool drawn_eye_region(float& fx, float& fy) {
    fx = fy = 1.0f;
    Geometry g;
    if (!opts.liveEyes || !debug_geometry(g)) return false;
    const LiveEyes le = live_of(g);
    if (!le.on()) return false;
    fx = static_cast<float>(le.fx());
    fy = static_cast<float>(le.fy());
    return true;
}
void live_eyes_settle(uint32_t n) {
    liveSettleFrames.store(n, std::memory_order_relaxed);
}
void live_eyes_for_tests(bool on) {
    opts.liveEyes = on;
}
void live_eyes_counts(uint64_t& scaled, uint64_t& cleared) {
    scaled = liveScaledPasses.load(std::memory_order_relaxed);
    cleared = liveOutsideClears.load(std::memory_order_relaxed);
}
bool list_eye_region(void* list, uint32_t& launchW, uint32_t& launchH, uint32_t& w, uint32_t& h) {
    launchW = launchH = w = h = 0;
    if (!opts.liveEyes || !list) return false;
    ListState& s = state_of(static_cast<List*>(list));
    LiveEyes le;
    live_list(s, le);  // (latches the list's region if it hasn't yet)
    Geometry g;
    if (s.liveLatched) {
        le = s.live;
    } else if (geometry_now(g)) {  // (not armed, or no geometry slot yet: the launch size)
        le = live_of(g);
        le.w = le.h = 0;
    } else {
        return false;
    }
    if (!le.launchW || !le.launchH) return false;
    launchW = le.launchW, launchH = le.launchH;
    if (le.on()) w = le.w, h = le.h;
    return true;
}
bool live_upscaler_scope(void* list, bool open) {
    return live_scope_set(list, open);
}
void live_eye_copy_old_for_tests(bool on) {
    liveEyeCopyOld.store(on);
}
void live_eye_counts(uint64_t& moved, uint64_t& cleared) {
    moved = liveEyeCopies.load(std::memory_order_relaxed);
    cleared = liveEyeClears.load(std::memory_order_relaxed);
}
int32_t set_live_constants(const std::vector<LiveRule>& rules) {
    auto kept = std::make_shared<std::vector<LiveRule>>();
    uint32_t wild = 0, refused = 0;
    std::vector<uint64_t> shaders;
    for (size_t i = 0; i < rules.size(); ++i) {
        if (const char* bad = live_rule_bad(rules[i])) {
            if (++refused <= 8)
                logf("d3d12 multiview: live eyes: constants: rule %zu (shader %016llx) refused: %s", i,
                     static_cast<unsigned long long>(rules[i].shader), bad);
            continue;
        }
        kept->push_back(rules[i]);
        if (!rules[i].shader)
            ++wild;
        else if (std::find(shaders.begin(), shaders.end(), rules[i].shader) == shaders.end())
            shaders.push_back(rules[i].shader);
    }
    const bool any = !kept->empty();
    AcquireSRWLockExclusive(&liveRulesLock);
    liveRules = any ? std::move(kept) : nullptr;
    ReleaseSRWLockExclusive(&liveRulesLock);
    // (0: none, nothing looked up at the eyes' calls; any other value: a new generation, every plan made again)
    static std::atomic<uint64_t> gens{0};
    liveRulesGen.store(any ? gens.fetch_add(1) + 1 : 0, std::memory_order_release);
    logf(
        "d3d12 multiview: live eyes: constants: %zu rule(s) taken (%u for every shader binding their cbuffer, %zu "
        "shader(s) by hash), %u refused",
        rules.size() - refused, wild, shaders.size(), refused);
    return static_cast<int32_t>(rules.size() - refused);
}
void live_consts_counts(uint64_t& copies, uint64_t& bound) {
    copies = liveCopies.load(std::memory_order_relaxed);
    bound = liveBoundCalls.load(std::memory_order_relaxed);
}
void live_consts_control(bool focusPatched) {
    liveControl.store(focusPatched, std::memory_order_relaxed);
}

void frame_from(Geometry g, double scale, double scaleY, bool offAxis) {
    eye_size(g.eyeW, g.eyeH);
    std::memcpy(g.given, g.centre, sizeof(g.given));
    g.offAxis = offAxis;
    {
        AcquireSRWLockShared(&tangentLock);
        const bool known = eyeTanKnown;
        float tan[2][4];
        std::memcpy(tan, eyeTan, sizeof(tan));
        ReleaseSRWLockShared(&tangentLock);
        if (offAxis && known) {
            place_off_axis(g,
                           tan);  // the compositor's centres: off the axis, which an asymmetric eye's NDC origin isn't
        } else if (known) {
            std::memcpy(g.tan, tan, sizeof(g.tan));
            g.tanKnown = true;
        }
        static std::atomic<int> saidPlace{-1};
        const int how = offAxis ? (known ? 1 : 2) : 0;
        if (saidPlace.exchange(how) != how) {
            float axis[2][2] = {};
            for (int e = 0; e < 2 && known; ++e) axis_ndc(tan[e], axis[e]);
            logf("d3d12 multiview: box centres %s (the eyes' axes at NDC %.4f %.4f and %.4f %.4f)",
                 how == 1   ? "off each eye's forward axis, placed with the located FOV (as the compositor places them)"
                 : how == 2 ? "off each eye's forward axis, but no located FOV yet: taken as NDC until one comes"
                            : "in each eye's NDC, as the mod gave them",
                 axis[0][0], axis[0][1], axis[1][0], axis[1][1]);
        }
    }
    std::string why;
    if (!geometry_usable(g, scale, scaleY, &why)) {
        if (say(kSayGeometry, 4))
            logf("d3d12 multiview: a frame's focus geometry ignored (%s): the last one stays", why.c_str());
        return;
    }
    focus_size(g, scale, scaleY);
    frame(g);
}

void set_switches(bool secondDraw, bool bind, bool censusOn) {
    if (opts.secondDraw != secondDraw || opts.bind != bind || opts.census != censusOn)
        logf("d3d12 multiview: switches: second draw %s, room bound %s, census %s", secondDraw ? "on" : "OFF (A/B)",
             bind ? "on" : "OFF (A/B)", censusOn ? "on" : "off");
    opts.secondDraw = secondDraw;
    opts.bind = bind;
    opts.census = censusOn;
}

void vram_test(uint64_t usage, uint64_t budget) {
    vramTestUsage.store(usage);
    vramTestBudget.store(budget);
}
void set_vram_guard(uint32_t percent) {
    opts.vramGuardPercent = percent;
}
void vram_restore_ms(double ms) {
    vramRestoreMs = ms > 0 ? ms : 10000;
}
void vram_guard_reset() {  // (the tests, on the thread that calls frame: no shed, no history)
    vramGuard = VramGuard{};
    vramOver.store(false);
    vramShedAsked.store(false);
    cull_shed(false);
}
uint64_t vram_refused() {
    return vramRefused.load();
}
void set_vram_guard_rooms(bool asBefore) {
    opts.vramGuardRooms = asBefore;
}
bool focus_textures_on_for_tests() {
    return opts.focusTextures;
}
void set_focus_textures(bool on) {
    opts.focusTextures = on;
    if (on) aa_state_hooks(true);  // (focus groups follow the graphics state; the tests' sets go out with their own)
}
uint32_t live_declared_for_tests(bool workerOff, const std::vector<uint8_t>& code, uint32_t space, uint32_t reg,
                                 uint64_t& onWorker, uint64_t& onRender) {
    liveDeclaredWorkerOff.store(workerOff);
    {
        std::lock_guard<std::mutex> lock(liveDeclaredLock);
        liveDeclared.clear();
    }
    const uint64_t w0 = liveDeclaredOnWorker.load(), r0 = liveDeclaredOnRender.load();
    auto kept = std::make_shared<const std::vector<uint8_t>>(code);
    LiveShader sh;
    sh.hash = live_hash(code.data(), code.size());
    sh.code = kept;
    live_declared_queue(sh.hash, kept, {space << 16 | (reg & 0xffff)});  // (the pipeline made)
    for (int i = 0; i < 500 && !workerOff && liveDeclaredOnWorker.load() == w0; ++i) Sleep(10);
    const uint32_t rows = live_declared_rows(sh, space, reg);  // (the render thread's first call that needs it)
    onWorker = liveDeclaredOnWorker.load() - w0;
    onRender = liveDeclaredOnRender.load() - r0;
    liveDeclaredWorkerOff.store(false);
    return rows;
}
float comp_share_for_tests(float renderScale, uint64_t& gateRuns) {
    Geometry g;
    g.renderScale = renderScale;
    const uint64_t r0 = upGateRuns.load();
    const float share = comp_share(g);
    gateRuns = upGateRuns.load() - r0;
    return share;
}
void focus_textures_settle_ms(uint32_t ms) {
    compSettleMs.store(ms);
}
void focus_upscale_wait_off_for_tests(bool off) {
    compModWaitOffForTests.store(off);
}
void focus_textures_memory_for_tests(int shortOrRoom, bool holdOff) {
    compDropShortForTests.store(shortOrRoom);
    compDropHoldOffForTests.store(holdOff);
}
bool focus_textures_drop_waiting() {
    return compDropHold.load();
}
void focus_textures_fail_next(uint32_t n) {
    compFailNext.store(n);
}
ID3D12Resource* focus_texture_of(ID3D12Resource* room) {
    AcquireSRWLockShared(&compLock);
    const std::shared_ptr<const CompSet> set = compActive;
    ReleaseSRWLockShared(&compLock);
    if (!set) return nullptr;
    const auto it = set->rooms.find(room);
    return it == set->rooms.end() ? nullptr : it->second->tex.Get();
}
void focus_textures_scale_off(bool off) {
    compScaleOff.store(off);
}
void focus_textures_kept(size_t& shaders, uint64_t& bytes, size_t& answers) {
    AcquireSRWLockShared(&compPsLock);
    shaders = compPs.size(), bytes = compPsBytes, answers = compGuards.size();
    ReleaseSRWLockShared(&compPsLock);
}
uint32_t packing_found_for_tests(uint32_t set) {
    return packingFound.exchange(set);
}
void focus_textures_hand_hold_off(bool off) {
    compHandHoldOff.store(off);
}
uint64_t focus_textures_reexecuted() {
    return compReexecuted.load();
}
uint32_t focus_textures_sets_alive() {
    return compSetsAlive.load();
}
void focus_textures_keep_list_sets(bool on) {
    compKeepListSets.store(on);
}
uint64_t focus_textures_epoch() {
    AcquireSRWLockShared(&compLock);
    const uint64_t e = compActive ? compActive->epoch : 0;
    ReleaseSRWLockShared(&compLock);
    return e;
}
uint64_t focus_textures_makes() {
    return compMakes.load();
}
uint64_t focus_textures_holds() {
    return compHolds.load();
}
void focus_textures_room_eye(uint32_t w, uint32_t h, uint32_t& oldW, uint32_t& oldH) {
    oldW = opts.eyeW, oldH = opts.eyeH;
    opts.eyeW = w, opts.eyeH = h;
}
void focus_textures_old_rooms_rule(uint32_t bits) {
    compOldRooms.store(bits);
}
void focus_aa_trace_for_tests(bool on) {
    opts.aaTrace = on;
}
uint64_t focus_textures_skipped(const char* name) {
    for (int i = 0; i < kCompSkips; ++i)
        if (name && std::strcmp(kCompSkipNames[i], name) == 0) return compSkips[i].load();
    return 0;
}
void focus_textures_no_hand_ms(uint32_t ms) {
    compNoHandMs.store(ms);
}
void focus_textures_old_hand_rule(bool on) {
    compOldHand.store(on);
}
void focus_textures_final_atlas_vp(bool on) {
    compAtlasVp.store(on);
}
void focus_textures_refuse_any_epoch(bool on) {
    compRefuseAnyEpoch.store(on);
}
bool geometry_latest(Geometry& out) {
    return geometry_now(out);
}
void focus_textures_size(uint32_t& w, uint32_t& h) {
    AcquireSRWLockShared(&compLock);
    w = compActive ? compActive->focusW : 0;
    h = compActive ? compActive->focusH : 0;
    ReleaseSRWLockShared(&compLock);
}
uint64_t vram_past() {
    return vramPast.load();
}
void focus_image_old_rule(bool on) {
    focusImageOldRule.store(on);
    for (FocusMakeState& f : focusMake) f.next.store(0);  // (asked again at once)
}
void focus_image_fail_next(uint32_t n) {
    focusMakeFailNext.store(n);
}
uint32_t focus_image_failures() {
    uint32_t n = 0;
    for (const FocusMakeState& f : focusMake) n += f.total.load();
    return n;
}
void focus_image_release() {
    std::lock_guard<std::mutex> compose(debug.composeLock);
    bury(std::move(debug.image));
    bury(std::move(debug.stage));
}
void vram_kinds(int& optionalRefused, int& focusImageMade) {
    constexpr uint64_t kMB = 1ull << 20;
    const uint64_t refused = vramRefused.load(), past = vramPast.load();
    optionalRefused = focusImageMade = 0;
    for (const VramWhat w : {kVramProbe, kVramCull, kVramFramegen}) {
        if (vram_room_for(device.Get(), kMB, w)) {
            vram_unmade(w, kMB);
        } else {
            ++optionalRefused;
        }
    }
    for (const VramWhat w : {kVramDebugRaw, kVramDebugImage}) {
        if (vram_room_for(device.Get(), kMB, w)) {
            vram_unmade(w, kMB);
            ++focusImageMade;
        }
    }
    vramRefused.store(refused);
    vramPast.store(past);
}
bool vram_shedding() {
    return vramOver.load();
}
uint64_t vram_counted_for_tests(uint32_t what) {
    return what < kVramFramegen + 1 ? vram_counted(static_cast<VramWhat>(what)) : 0;
}
void vram_book_for_tests(ID3D12Resource* r, uint32_t what, uint64_t bytes, bool tracked) {
    if (what > kVramFramegen) return;
    vramMade[what].fetch_add(bytes);
    if (tracked) vram_alive(r, static_cast<VramWhat>(what), bytes);
}
int focus_aa_fsr_for_tests(int eye, bool& fsrOn) {
    std::lock_guard<std::mutex> lock(aa.lock);
    fsrOn = aa.fsrOk;
    return aa.eyes[eye & 1].view ? 1 : 0;
}
void focus_aa_forget_for_tests() {
    std::lock_guard<std::mutex> lock(aa.lock);
    for (int e = 0; e < 2; ++e) {
        aa_fsr_let_go(aa.eyes[e], e, "the tests");
        aa.eyes[e].modWorked = aa.eyes[e].said = aa.eyes[e].saidMod = false;
    }
}
void slice1_booked(const void* room, bool& drawn, bool& firstTarget) {
    AcquireSRWLockShared(&tallyLock);
    drawn = slice1Drawn.drawn(room);
    ID3D12Resource* r = static_cast<ID3D12Resource*>(const_cast<void*>(room));
    firstTarget = tallies.count(r) || talliesLast.count(r);
    ReleaseSRWLockShared(&tallyLock);
}

void set_touch(bool roomsOn, bool rootOn) {
    if (opts.rooms != roomsOn || opts.root != rootOn)
        logf("d3d12 multiview: bisect: second slices %s, root signature append %s", roomsOn ? "on" : "OFF",
             rootOn ? "on" : "OFF");
    opts.rooms = roomsOn;
    opts.root = rootOn;
}

bool focus_source(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, FocusSource& out) {
    out = {};
    if (list) grp_flush(list, kGrpOurs);  // (focus groups: a mod's reader of the focus views after their draws)
    Geometry g;
    // (focus textures: the rects at the size the list's focus views are drawn at, its set's)
    if (!resource || !list || !(opts.stages & kStageDlss) || !is_active() || post_blocked() ||
        !reader_geometry(state_of(list), g))
        return false;
    ID3D12Resource* room = nullptr;
    int how = 0;
    if (room_of(resource)) {
        room = resource;
        how = 1;
    } else {
        AcquireSRWLockShared(&lineageLock);
        if (const auto it = lineage.find(resource); it != lineage.end() && room_of(it->second.room)) {
            room = it->second.room;
            how = it->second.how;
        }
        ReleaseSRWLockShared(&lineageLock);
    }
    if (!room && is_live(resource)) {  // the only single-sample room texture of its format
        const DXGI_FORMAT f = real_desc(resource).Format;
        int found = 0;
        AcquireSRWLockShared(&roomLock);
        for (const auto& [r, info] : rooms)
            if (info.samples == 1 && copy_compatible(info.format, f) && ++found == 1) room = r;
        ReleaseSRWLockShared(&roomLock);
        if (found != 1) room = nullptr;
        how = room ? 4 : 0;
    }
    Room r{};
    if (!room || !room_of(room, &r) || r.samples != 1) {
        if (say(kSaySource, 8))
            logf(
                "d3d12 multiview: dlss: texture %p traced to no single-sample room texture: its focus views aren't "
                "found",
                static_cast<void*>(resource));
        return false;
    }
    ListState& ls = state_of(list);
    FocusAt at;
    if (!focus_at(ls, room, r, at)) {  // (a set without this room's texture: never slice 1's stale views)
        if (say(kSaySource, 8))
            logf("d3d12 multiview: dlss: room texture %p has no focus texture in this list's set: no focus source",
                 static_cast<void*>(room));
        return false;
    }
    out.room = at.resource;
    out.key = room;
    out.subresource = at.sub;
    out.how = how;
    out.format = r.format;
    focus_rects(g, out.rect, out.density);
    if (at.comp) {  // (its state in this list: exact, the texture rests in kCompRest between lists)
        out.state = comp_state(ls, at.resource);
        out.stateFrom = 1;
        compSourced.store(true, std::memory_order_relaxed);
        bump(kFocusSources);
        compSourcedFrame.store(frames.load(std::memory_order_relaxed), std::memory_order_relaxed);
        if (say(kSaySource, 8))
            logf(
                "d3d12 multiview: dlss: texture %p's focus views are in room texture %p's focus texture %p (%ux%u, "
                "views %ux%u; state 0x%x in the list)",
                static_cast<void*>(resource), static_cast<void*>(room), static_cast<void*>(at.resource), at.w, at.h,
                g.focusW, g.focusH, static_cast<unsigned>(out.state));
        return true;
    }
    // Slice 1's state (it follows slice 0's: the barriers are mirrored): this list's barriers, else the state the list
    // closed last that moved it left it in; else not known (the caller copies nothing).
    D3D12_RESOURCE_STATES st{};
    uint32_t booked = 0;
    if (state_in_list(state_of(list), room, 0, st)) {
        out.state = st;
        out.stateFrom = 1;
    } else if (submitBook) {  // (our spliced list: the queue's book, when book_refusal takes it)
        const char* why = "";
        (void)booked;
        if (book_state(room, 0, st, why)) {
            out.state = st;
            out.stateFrom = 1;
        } else if (closed_state(room, 0, st)) {
            out.state = st;
            out.stateFrom = 2;
            out.carriedWhy = why;
        }
    } else if (closed_state(room, 0, st)) {  // (carried from the list closed last: never exact by itself)
        out.state = st;
        out.stateFrom = 2;
        const char* why = "";
        closed_state_exact(room, 0, list, st, why);
        out.carriedWhy = why ? why : "closed last, not necessarily submitted last";
    }
    bump(kFocusSources);
    compSourcedFrame.store(frames.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (say(kSaySource, 8))
        logf("d3d12 multiview: dlss: texture %p's focus views are in room texture %p (%s; fmt %d, state 0x%x %s)",
             static_cast<void*>(resource), static_cast<void*>(room),
             how == 1   ? "itself"
             : how == 2 ? "copied from it"
             : how == 3 ? "made by a pass that read it"
                        : "the only room texture of its format",
             static_cast<int>(r.format), static_cast<unsigned>(out.state),
             out.stateFrom == 1   ? "in the list"
             : out.stateFrom == 3 ? "carried, exact (set by a barrier of a list already submitted on this list's queue)"
             : out.stateFrom == 2 ? "carried from the list closed last that moved it, not exact"
                                  : "NOT known (no barrier in this list or a closed one)");
    return true;
}

// Stage 3: focus view `eye` of a source out of slice 1 into the mod's texture at 0,0 (its upscaler's input). D3D12
// copies a depth-stencil resource only whole: that one goes whole into a stage of ours first (as frame generation's
// copies), the focus view then out of the stage. Refused (0, a line) when slice 1's state isn't known.
SRWLOCK copyStageLock = SRWLOCK_INIT;

namespace impl {

void forget_stage(ID3D12Resource* room) {  // (the room texture dropped)
    ComPtr<ID3D12Resource> gone;
    AcquireSRWLockExclusive(&copyStageLock);
    if (const auto it = copyStages.find(room); it != copyStages.end()) {
        gone = std::move(it->second.first);
        copyStages.erase(it);
    }
    ReleaseSRWLockExclusive(&copyStageLock);
    if (gone) bury(std::move(gone));
}

}  // namespace impl
}  // namespace simqvfr::mv12
