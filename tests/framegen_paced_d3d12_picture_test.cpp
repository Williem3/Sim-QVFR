// Offline check of the D3D12 paced frame generator's picture (layer/framegen_paced_d3d12/picture.h) and of the lease
// on the core's input rings (engine/multiview/framegen_lease.h), on a WARP device with the D3D12 debug layer on:
// - the lease on real ring entries: a copy goes past a leased one, none free when all are, free again once the reader's
//   fence passes, all let go at the session's end; an entry written again after it was handed is refused (control: that
//   check off);
// - generated frames that could not be drawn: a passing cause (inputs missing, a ring in use) pauses the warp and it
//   is tried again; a fault (a format the warp can't use) ends it for the session;
// - take_picture with a mod of no game in particular handing vectors and depth of its own: each frame's reason (the
//   first, depth not handed yet, vectors of another frame, complete) and the second's line that counts them;
// - a mod's own textures copied into the engine's 3 slots on the game's queue: a held frame keeps its slot, a slot
//   comes back once our fence passed its last read (FramePicture's end), and the copies' lists come back by themselves;
// - an eye whose swapchain has no stand-in shown and one not inside its swapchain: two reasons, two lines; a mod's
//   typeless vectors and depth copied in their family's readable format;
// - a mod whose framegen_view faults: the caller's guard catches it and no lock of ours stays held (control: the mod
//   called under the picture's lock, as before); faults while copies are recorded: their slots lost, counted, and once
//   none is left each frame shown twice without a stall; a size change every frame while the game queue is held: the
//   old textures kept until their copies ran (control: let go at once, as before);
// - framegen_paced_dump: a list never sent writes nothing; a sent one is written by the dump's own thread;
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_warp_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../src/games/ace/game.h"
#include "../src/games/adapter.h"
#include "engine/d3d12_multiview.h"
#include "engine/multiview/framegen_lease.h"
#include "layer/framegen_paced_d3d12/dump.h"
#include "layer/framegen_paced_d3d12/engine.h"
#include "layer/framegen_paced_d3d12/picture.h"
#include "layer/framegen_paced_d3d12/state.h"
#include "layer/layer.h"
#include "layer/state.h"
#include "log.h"
#include "test_util.h"

namespace {

using Microsoft::WRL::ComPtr;
namespace mv12 = simqvfr::mv12;
namespace fg = simqvfr::layer::framegen_paced_d3d12;
constexpr const char* kName = "framegen_paced_d3d12_picture";

ComPtr<ID3D12Device> device;
ComPtr<ID3D12Fence> fence;
ComPtr<ID3D12CommandQueue> queue;
ComPtr<ID3D12CommandAllocator> allocator;
ComPtr<ID3D12GraphicsCommandList> list;
uint64_t fenceValue = 0;
size_t logStart = 0;

// The debug layer's errors since the last call.
int debug_errors() {
    ComPtr<ID3D12InfoQueue> q;
    if (FAILED(device.As(&q))) return 0;
    int errors = 0;
    for (UINT64 i = 0, count = q->GetNumStoredMessages(); i < count; ++i) {
        SIZE_T size = 0;
        q->GetMessage(i, nullptr, &size);
        std::string b(size, '\0');
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(b.data());
        if (SUCCEEDED(q->GetMessage(i, m, &size)) &&
            (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)) {
            if (errors < 3) std::printf("     debug layer: %s\n", m->pDescription);
            ++errors;
        }
    }
    q->ClearStoredMessages();
    return errors;
}

// The list begun, then sent and waited for: the fence value it was sent with.
void begin() {
    allocator->Reset();
    list->Reset(allocator.Get(), nullptr);
}
uint64_t send() {
    list->Close();
    ID3D12CommandList* lists[1] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence.Get(), ++fenceValue);
    while (fence->GetCompletedValue() < fenceValue) Sleep(1);
    return fenceValue;
}

// Everything sent to the queue so far done.
void idle() {
    queue->Signal(fence.Get(), ++fenceValue);
    while (fence->GetCompletedValue() < fenceValue) Sleep(1);
}

ComPtr<ID3D12Resource> texture(uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags,
                               D3D12_RESOURCE_STATES state, uint32_t slices = 1) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = (UINT16)slices;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    return r;
}
int count_in_log(const std::string& text) {
    const std::string log = read_text(simqvfr::log_file()).substr(logStart);
    int c = 0;
    for (size_t at = 0; (at = log.find(text, at)) != std::string::npos; at += text.size()) ++c;
    return c;
}

void gate(const char* name, bool ok, const std::string& values, const char* why) {
    char what[512];
    std::snprintf(what, sizeof(what), "%s gate %s: %s -> %s%s%s", kName, name, values.c_str(), ok ? "PASS" : "CHECK (",
                  ok ? "" : why, ok ? "" : ")");
    check(ok, what);
}
void control(const char* name, bool failed, const std::string& values) {
    char what[512];
    std::snprintf(what, sizeof(what), "%s gate %s control: %s -> %s", kName, name, values.c_str(),
                  failed ? "FAIL as it must" : "PASS (CHECK: the planted defect went unseen)");
    check(failed, what);
}
std::string n(uint64_t v) {
    return std::to_string(v);
}

// The newest entry of view 0 as framegen_view hands it.
ID3D12Resource* handed() {
    mv12::FramegenView v;
    return mv12::framegen_view(0, v) ? v.motion : nullptr;
}

void lease_ring() {
    printf(" the lease on the core's rings\n");
    fg::SessionPicture counted;  // the picture line's counts of the rings, from here on
    ++counted.counts.frames;
    fg::log_picture(counted, 1.0);
    mv12::set_framegen_for_tests(true);
    mv12::framegen_ring_for_tests(0, device.Get(), 2);  // entries 0-2, the newest 2, the next copy into 2
    const mv12::FgLeaseCounts c0 = mv12::framegen_lease_counts();
    ID3D12Resource* two = handed();
    uint64_t twoFrame = 0;
    const bool leased =
        mv12::framegen_lease(two, fence.Get(), mv12::kFgLeaseHeld, &twoFrame) == mv12::FgLeaseResult::Leased;
    // (the picture's own multiview frame: the leased entry's, entry 2 holds 102; the dump labels its blocks by it)
    gate("lease_frame", twoFrame == 102, "the leased entry's frame=" + n(twoFrame) + " (102 wanted)",
         "the lease doesn't say which multiview frame the picture holds");
    uint64_t notRingFrame = 7;
    mv12::framegen_lease(nullptr, fence.Get(), mv12::kFgLeaseHeld, &notRingFrame);
    control("lease_frame", notRingFrame == 7, "no ring texture: the frame left as it was (" + n(notRingFrame) + ")");
    const int past = mv12::framegen_copy_for_tests(0);  // past 2 (leased) into 0
    ID3D12Resource* zero = handed();
    mv12::framegen_lease(zero, fence.Get(), mv12::kFgLeaseHeld);
    const int next = mv12::framegen_copy_for_tests(0);  // into 1
    ID3D12Resource* one = handed();
    mv12::framegen_lease(one, fence.Get(), mv12::kFgLeaseHeld);
    const int none = mv12::framegen_copy_for_tests(0);  // all three leased
    const mv12::FgLeaseCounts c1 = mv12::framegen_lease_counts();
    gate("lease_skip",
         leased && past == 0 && next == 1 && none == -1 && c1.skipped == c0.skipped + 1 &&
             c1.noneFree == c0.noneFree + 1,
         "leased=" + n(leased) + " past_a_leased_entry_into=" + std::to_string(past) + " then=" + std::to_string(next) +
             " all_leased=" + std::to_string(none) + " skipped=" + n(c1.skipped - c0.skipped) +
             " none_free=" + n(c1.noneFree - c0.noneFree),
         "a copy into a leased entry, or one copied when none was free");

    // Entry 1 read until the fence reaches 5: busy before, free after.
    const uint64_t at = fence->GetCompletedValue() + 5;
    mv12::framegen_lease(one, fence.Get(), at);
    const int before = mv12::framegen_copy_for_tests(0);
    fence->Signal(at);
    fenceValue = at;  // (the queue's next signals go past it, or waits for them would end at once)
    const int after = mv12::framegen_copy_for_tests(0);
    gate("lease_fence", before == -1 && after == 1,
         "before_the_fence=" + std::to_string(before) + " after_the_fence=" + std::to_string(after),
         "the entry not free once the reader's fence passed, or free before");

    // Entry 1 was written again after it was handed (the copy just above): its lease is refused.
    const mv12::FgLeaseResult again = mv12::framegen_lease(one, fence.Get(), mv12::kFgLeaseHeld);
    const mv12::FgLeaseCounts c2 = mv12::framegen_lease_counts();
    gate("lease_rewritten", again == mv12::FgLeaseResult::Rewritten && c2.rewritten == c1.rewritten + 1,
         "result=" + std::to_string((int)again) + " rewritten=" + n(c2.rewritten - c1.rewritten),
         "a lease on an entry that holds the next frame by now");
    mv12::set_lease_check_for_tests(false);
    const mv12::FgLeaseResult unchecked = mv12::framegen_lease(one, fence.Get(), mv12::kFgLeaseHeld);
    mv12::set_lease_check_for_tests(true);
    control("lease_rewritten", unchecked == mv12::FgLeaseResult::Leased,
            "the seq check off: result=" + std::to_string((int)unchecked) +
                " (leased: frame N's poses with N+1's vectors)");

    ++counted.counts.frames;
    fg::log_picture(counted, 1.0);
    const bool line = count_in_log(
                          "ring entries (3 a view): none free 2, past a leased one 2, written again before the "
                          "lease 1;") == 1;
    gate("ring_counts", line, "the picture line counted none_free=2 past_a_leased_one=2 written_again=1: " + n(line),
         "the line doesn't say how often the rings ran out");
    // FramePicture returns each hold. Turning off or ending a different session cannot cancel it.
    fg::forget_picture(counted);
    fg::release_picture(counted);
    const bool heldThroughEnd = mv12::framegen_copy_for_tests(0) == -1;
    ComPtr<ID3D12Fence> peer;
    const bool made = SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&peer)));
    const auto hold = [&](fg::FramePicture& picture, ID3D12Fence* reader) {
        if (mv12::framegen_lease(two, reader, mv12::kFgLeaseHeld) != mv12::FgLeaseResult::Leased) return false;
        picture.ours = reader;
        picture.leased.emplace_back(two);
        return true;
    };
    fg::FramePicture other, unused;
    const bool acquired = made && hold(other, peer.Get()) && hold(unused, fence.Get());
    mv12::framegen_lease(two, fence.Get(), fenceValue + 1);
    other.read = 1;
    other.give_back();
    mv12::framegen_leases_end();
    const bool first = mv12::framegen_copy_for_tests(0) == -1;
    unused.give_back();  // a second frame returned unused; the earlier read still matters
    const bool peerDone = made && SUCCEEDED(peer->Signal(1));
    mv12::framegen_leases_end();
    const bool pending = mv12::framegen_copy_for_tests(0) == -1;
    const bool done = SUCCEEDED(fence->Signal(++fenceValue));
    mv12::framegen_leases_end();
    gate("lease_readers", acquired && heldThroughEnd && first && peerDone && pending && done,
         "held across cleanup=" + n(heldThroughEnd) + " pending after peer=" + n(pending),
         "a peer release or a live disable let the core overwrite a pending reader");
    control("lease_readers", !mv12::fg_lease_retired(0, 1, UINT64_MAX) && !mv12::fg_lease_retired(1, 0, 9),
            "device removed or hold outstanding: neither can free the entry");
    mv12::framegen_lease(zero, fence.Get(), 0);
    mv12::framegen_lease(one, fence.Get(), 0);
    mv12::framegen_leases_end();
    const int freed = mv12::framegen_copy_for_tests(0);
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = d.Height = 8;
    d.DepthOrArraySize = d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R16G16_FLOAT;
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> mine;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    IID_PPV_ARGS(&mine));
    const mv12::FgLeaseResult notRing = mv12::framegen_lease(mine.Get(), fence.Get(), mv12::kFgLeaseHeld);
    gate(
        "lease_end", freed == 2 && notRing == mv12::FgLeaseResult::NotRing,
        "after_leases_end_the_next_copy_into=" + std::to_string(freed) + " own_texture=" + std::to_string((int)notRing),
        "a lease left after the session's end, or a texture of the mod's own taken for a ring entry");
    mv12::framegen_ring_for_tests(0, nullptr, 0);
    mv12::set_framegen_for_tests(false);
}

// A stand-in chain of one 64 x 48 image, `format` its swapchain's, and a frame whose eye 0 is all of it.
struct OneEye {
    fg::Chain chain;
    std::vector<fg::PictureUse> uses;
    ComPtr<ID3D12Resource> motion, depth, real;
    OneEye(DXGI_FORMAT format, bool vectors) {
        chain.format = format;
        chain.width = 64, chain.height = 48;
        chain.images.resize(1);
        chain.images[0].res = texture(64, 48, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET);
        real = texture(64, 48, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (vectors) {
            motion = texture(32, 24, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            depth = texture(32, 24, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        uses.push_back({&chain, 0});
    }
    void into(fg::FramePicture& p) const {
        const float tan[4] = {-1, 1, 1, -1};
        fg::warp12::EyeSource& e = p.eye[0];
        e.colour = chain.images[0].res.Get();
        e.w = 64, e.h = 48;
        std::memcpy(e.tan, tan, sizeof(tan));
        e.outer.motion = motion.Get();
        e.outer.depth = depth.Get();
        e.outer.w = 32, e.outer.h = 24;
        std::memcpy(e.outer.tan, tan, sizeof(tan));
        std::memcpy(e.outer.prevTan, tan, sizeof(tan));
        p.eyeUse[0] = 0;
        p.moves = true;
    }
};

// Three generated frames in a row not drawn, each in a list of its own, from `slot` on: the slots' draws asked after.
struct Failed {
    bool brokenAfter = false, drawsInPause = true, drawsAfter = false;
    int drawn = 0;
};
// `fraction` below 0: Picture Perfect's (moved back, in the slot before the frame's own).
Failed fail_three(fg::SessionPicture& sp, const OneEye& one, int64_t slot, float fraction = 0.5f) {
    fg::FramePicture p;
    one.into(p);
    Failed f;
    for (int i = 0; i < 3; ++i) {
        begin();
        f.drawn += fg::record_moved(sp, list.Get(), queue.Get(), p, one.uses, 0, one.real.Get(), 1, fraction);
        const uint64_t value = send();
        fg::picture_submitted(sp, p, fence.Get(), value, 0, 1, fraction, slot + i);
    }
    bool draw = false;
    f.brokenAfter = sp.broken;
    const int64_t due = fraction < 0 ? 1 : -1;  // its due slot after the one asked about, or before it
    fg::picture_fraction(sp, p, slot + 3, slot + 3 + due, slot, 11'000'000, 0, draw);
    f.drawsInPause = draw;
    fg::picture_fraction(sp, p, slot + 200, slot + 200 + due, slot + 197, 11'000'000, 0, draw);
    f.drawsAfter = draw;
    return f;
}

void draw_failures(float fraction) {
    const bool back = fraction < 0;
    printf(" generated frames not drawn%s\n", back ? " (picture perfect: moved back)" : "");
    const int logs = count_in_log("then generated frames tried again");
    const int brokenLogs = count_in_log("until the game restarts");
    {
        fg::SessionPicture sp;
        const OneEye noVectors(DXGI_FORMAT_R8G8B8A8_UNORM, false);  // a passing cause: no vectors this frame
        const Failed f = fail_three(sp, noVectors, 1000, fraction);
        const int said = count_in_log("then generated frames tried again") - logs, errors = debug_errors();
        gate(back ? "passing_cause_pp" : "passing_cause",
             !f.brokenAfter && !f.drawsInPause && f.drawsAfter && f.drawn == 0 && said == 1 && errors == 0,
             "drawn=" + n(f.drawn) + " broken=" + n(f.brokenAfter) + " draws_in_the_pause=" + n(f.drawsInPause) +
                 " draws_after_it=" + n(f.drawsAfter) + " said=" + std::to_string(said) +
                 " debug_errors=" + std::to_string(errors),
             "a passing cause ended the warp for the session, or it never paused or never came back");
        fg::release_picture(sp);
    }
    {
        fg::SessionPicture sp;
        const OneEye badFormat(DXGI_FORMAT_R32G32_FLOAT, true);  // a fault: the image can't be viewed so
        const Failed f = fail_three(sp, badFormat, 2000, fraction);
        const int errors = debug_errors();
        gate(back ? "fault_pp" : "fault",
             f.brokenAfter && !f.drawsAfter && f.drawn == 0 && count_in_log("until the game restarts") > brokenLogs &&
                 errors == 0,
             "drawn=" + n(f.drawn) + " broken=" + n(f.brokenAfter) + " draws_later=" + n(f.drawsAfter) +
                 " debug_errors=" + std::to_string(errors),
             "a fault that stays was tried again, or not said");
        fg::release_picture(sp);
    }
}

// ---------------------------------------------------------------- take_picture

// A mod of no game in particular: the eyes' vectors and depth in textures of its own (not the core's rings).
class FakeMod final : public simqvfr::games::GameAdapter {
  public:
    ComPtr<ID3D12Resource> motion[2], depth[2];
    bool fresh = true, withDepth = true, faults = false;
    uint32_t w = 32, h = 24;  // the region it hands (its textures at least as large)
    const simqvfr::games::GameInfo* info() const override { return &ace::kGame; }
    bool qvfr_start(const simqvfr::games::QvfrStart&) override { return true; }
    void qvfr_set_gaze(const float (&)[2][2], const bool (&)[2], bool) override {}
    bool qvfr_take_frame(simqvfr::Views4Frame&) override { return false; }
    bool qvfr_latest_frame(simqvfr::Views4Frame&) override { return false; }
    void qvfr_set_live_layout(const simqvfr::Views4Layout&) override {}
    void qvfr_set_live(double, double, double, bool) override {}
    bool qvfr_dlss_held() override { return false; }
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override {
        render[0] = render[1] = output[0] = output[1] = 0;
    }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    void qvfr_frame_end() override {}
    bool framegen_view(int view, simqvfr::games::FramegenView& out) override {
        if (view < 0 || view > 1) return false;  // (no focus views of its own)
        if (faults) *static_cast<volatile int*>(nullptr) = 0;  // an access violation inside the mod
        out = {};
        out.motion12 = motion[view].Get();
        out.depth12 = withDepth ? depth[view].Get() : nullptr;
        out.motionState = out.depthState = (int)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        out.width = out.viewWidth = w;
        out.height = out.viewHeight = h;
        out.depthTerms[1] = 0.015;
        out.fresh = fresh;
        out.reactive12 = reactive[view].Get();  // (null unless a scene gives one)
        out.reactiveState = (int)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        out.reactiveBits = reactiveBits;
        return true;
    }
    ComPtr<ID3D12Resource> reactive[2];
    int reactiveBits = 0;
};
FakeMod mod;

// The layer's output chain (two stand-ins, the eyes side by side) and a frame of it as the composition submitted it.
struct Output {
    fg::Chain chain;
    XrSpace space = reinterpret_cast<XrSpace>(0x5);
    Output() {
        chain.h = reinterpret_cast<XrSwapchain>(0x1234);
        chain.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        chain.width = 128, chain.height = 48;
        chain.images.resize(fg::kImages);
        for (fg::Chain::Image& i : chain.images)
            i.res = texture(128, 48, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    // Frame `time` in stand-in `image`: its layers into `kept`, the composition's record of its eyes as views4 keeps it.
    std::vector<fg::PictureUse> frame(int image, XrTime time, fg::Kept& kept) {
        XrCompositionLayerProjectionView v[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                 {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
        for (int e = 0; e < 2; ++e) {
            v[e].pose.orientation.w = 1;
            v[e].pose.position = {e ? 0.032f : -0.032f, 1.2f, 0};
            v[e].fov = {-0.8f, 0.8f, 0.7f, -0.7f};
            v[e].subImage = {chain.h, {{e * 64, 0}, {64, 48}}, 0};
        }
        XrCompositionLayerProjection p{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        p.space = space;
        p.viewCount = 2;
        p.views = v;
        const XrCompositionLayerBaseHeader* layers[1] = {reinterpret_cast<const XrCompositionLayerBaseHeader*>(&p)};
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.displayTime = time;
        info.layerCount = 1;
        info.layers = layers;
        kept.copy(info);
        simqvfr::layer::Quad& q = simqvfr::layer::quad;
        q.outChain = chain.h;
        q.fgEyes.resize(1);
        for (int e = 0; e < 2; ++e) {
            const float tan[4] = {std::tan(-0.8f), std::tan(0.8f), std::tan(0.7f), std::tan(-0.7f)};
            std::memcpy(q.fgEyes[0].outerTan[e], tan, sizeof(tan));
        }
        q.fgEyes[0].focus = false;
        q.fgSubmitted = 0;
        q.fgSubmittedFrame = simqvfr::layer::endFrames;
        return {{&chain, image}};
    }
};

fg::Why take(fg::SessionPicture& sp, Output& o, int image, XrTime time, fg::FramePicture& p) {
    fg::Kept kept;
    const std::vector<fg::PictureUse> uses = o.frame(image, time, kept);
    fg::take_picture(sp, device.Get(), queue.Get(), fence.Get(), kept, uses, time, true, p);
    fg::Input missing;
    fg::Why why;
    fg::picture_ready(sp, missing, why);
    return why;
}

void reasons() {
    printf(" take_picture: each frame's reason\n");
    for (int e = 0; e < 2; ++e) {
        mod.motion[e] = texture(32, 24, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        mod.depth[e] = texture(32, 24, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    simqvfr::layer::game = &mod;
    fg::SessionPicture sp;
    Output o;
    const int neither = count_in_log("are neither the core's rings nor");
    fg::Why why[4];
    {
        fg::FramePicture p;
        why[0] = take(sp, o, 0, 1000, p);
    }
    mod.withDepth = false;
    {
        fg::FramePicture p;
        why[1] = take(sp, o, 1, 2000, p);
    }
    mod.withDepth = true;
    mod.fresh = false;
    {
        fg::FramePicture p;
        why[2] = take(sp, o, 0, 3000, p);
    }
    mod.fresh = true;
    {
        fg::FramePicture p;
        why[3] = take(sp, o, 1, 4000, p);
    }
    fg::log_picture(sp, 1.0);
    const bool counted = count_in_log(
                             "not complete: 1 the mod's vectors of another frame, or handed already, 1 vectors "
                             "without depth (its terms not known yet), 1 no frame with inputs just before it") == 1;
    const bool lastSaid = count_in_log("(last frame: inputs complete)") >= 1;
    gate("reasons",
         why[0] == fg::Why::FirstFrame && why[1] == fg::Why::DepthUnknown && why[2] == fg::Why::NotFresh &&
             why[3] == fg::Why::Complete && counted && lastSaid &&
             count_in_log("are neither the core's rings nor") == neither,
         std::string("first=") + fg::why_text(why[0]) + " no_depth=" + fg::why_text(why[1]) +
             " not_fresh=" + fg::why_text(why[2]) + " then=" + fg::why_text(why[3]) + " counted=" + n(counted) +
             " last_said=" + n(lastSaid),
         "a frame given another reason than its own, the line not counting them, or missing depth called uncopyable");
    idle();  // (the copies' list on the queue done before it goes)
    fg::release_picture(sp);
    simqvfr::layer::game = nullptr;
}

// ---------------------------------------------------------------- the copies of a mod's own textures

void copies() {
    printf(" take_picture: a mod's own textures copied\n");
    simqvfr::layer::game = &mod;
    mod.fresh = mod.withDepth = true;
    fg::SessionPicture sp;
    Output o;
    XrTime time = 1000;
    int image = 0;
    auto frame = [&](fg::FramePicture& p) {
        time += 1000;
        image ^= 1;
        return take(sp, o, image, time, p);
    };
    {
        fg::FramePicture first;
        frame(first);  // (no frame before it)
    }
    // Three frames held (shown, pending, being drawn): each holds a slot; a fourth finds none.
    std::vector<std::unique_ptr<fg::FramePicture>> held;
    fg::Why heldWhy[3];
    for (int i = 0; i < 3; ++i) {
        held.push_back(std::make_unique<fg::FramePicture>());
        heldWhy[i] = frame(*held.back());
    }
    const bool copied = held[0]->slot && held[0]->eye[0].outer.motion &&
                        held[0]->eye[0].outer.motion != mod.motion[0].Get() &&
                        held[0]->eye[0].outer.motionState == fg::warp12::kShaderRead;
    fg::Why fourth;
    {
        fg::FramePicture p;
        fourth = frame(p);
    }
    // The first held one goes, read by our queue up to a value its fence hasn't reached: its slot not yet free.
    idle();
    const uint64_t readUntil = fenceValue + 100;
    fg::CopySlot* freed = held[0]->slot.get();
    held[0]->read = readUntil;
    held.erase(held.begin());
    fg::Why whileRead, afterRead;
    const fg::CopySlot* reused = nullptr;
    {
        fg::FramePicture p;
        whileRead = frame(p);
    }
    fence->Signal(readUntil);
    fenceValue = readUntil;
    {
        fg::FramePicture p;
        afterRead = frame(p);
        reused = p.slot.get();
    }
    gate("copy_slots",
         heldWhy[0] == fg::Why::Complete && heldWhy[1] == fg::Why::Complete && heldWhy[2] == fg::Why::Complete &&
             copied && fourth == fg::Why::CopyNotMade && whileRead == fg::Why::CopyNotMade &&
             afterRead == fg::Why::Complete && reused == freed,
         std::string("three_held=") + fg::why_text(heldWhy[2]) + " copied=" + n(copied) +
             " fourth=" + fg::why_text(fourth) + " while_its_last_read_runs=" + fg::why_text(whileRead) +
             " after_it=" + fg::why_text(afterRead) + " the_same_slot=" + n(reused == freed),
         "a slot handed out while a frame holds it or our queue reads it, or not handed back once free");
    // Frames one after another, each let go: the copies' lists come back by their own fence, every frame copied.
    held.clear();
    int complete = 0;
    for (int i = 0; i < 10; ++i) {
        fg::FramePicture p;
        complete += frame(p) == fg::Why::Complete;
        idle();
    }
    idle();
    const int errors = debug_errors();
    gate("copy_lists", complete == 10 && errors == 0,
         "frames=10 copied=" + n(complete) + " debug_errors=" + std::to_string(errors),
         "a copy list never handed back (no caller's signal needed any more)");
    // Keep two real slots occupied. A cancelled input has to give the third one back on every restart,
    // but only once the game's Signal after the copies has actually completed.
    {
        auto session = std::make_shared<fg::Session>();
        fg::FramePicture a, b;
        bool ready =
            session->gameFence.open(device.Get()) && frame(a) == fg::Why::Complete && frame(b) == fg::Why::Complete;
        constexpr int rounds = fg::kCopySlots + 2;
        int refused = 0, reclaimed = 0;
        fg::CopySlot* third = nullptr;
        for (int i = 0; ready && i < rounds; ++i) {
            auto cancelled = std::make_shared<fg::Frame>();
            cancelled->picture = std::make_shared<fg::FramePicture>();
            if (frame(*cancelled->picture) != fg::Why::Complete || !cancelled->picture->slot) break;
            if (!third) third = cancelled->picture->slot.get();
            if (cancelled->picture->slot.get() != third || third == a.slot.get() || third == b.slot.get()) break;
            const uint64_t prior = session->gameFence.done();
            const uint64_t value = session->gameFence.signal(queue.Get());
            if (!value || value <= prior) break;
            cancelled->done = value;
            session->withheld.push_back(std::move(cancelled));
            std::vector<fg::FramePtr> retired;
            session->retire_withheld(prior, retired);  // deterministic pre-Signal observation
            session->retire_withheld(UINT64_MAX, retired);
            fg::FramePicture denied;
            if (retired.empty() && third->frames == 1 && frame(denied) == fg::Why::CopyNotMade) ++refused;
            if (!session->gameFence.wait(value, 2000)) break;
            session->retire_withheld(session->gameFence.done(), retired);
            if (retired.size() != 1 || !session->withheld.empty() || third->frames != 1) break;
            retired.clear();  // the caller has released the session lock
            if (third->frames == 0) ++reclaimed;
        }
        idle();
        control("cancelled_slots", refused == rounds, "early copies refused=" + n(refused));
        gate("cancelled_slots", ready && reclaimed == rounds && !debug_errors(),
             "same slot reclaimed=" + n(reclaimed) + " rounds=" + n(rounds),
             "tracked pictures consumed the three copy slots across restarts");
    }
    fg::release_picture(sp);
    simqvfr::layer::game = nullptr;
}

void eyes_and_formats() {
    printf(" take_picture: the eye's swapchain, a typeless source\n");
    simqvfr::layer::game = &mod;
    fg::Why notShown, misfit;
    {
        fg::SessionPicture sp;
        Output o;
        o.chain.shared = false;  // (a depth swapchain's: its stand-ins never shown)
        fg::FramePicture p;
        notShown = take(sp, o, 0, 1000, p);
    }
    {
        fg::SessionPicture sp;
        Output o;
        o.chain.width = 100;  // the right eye at 64..128 is not inside it
        fg::FramePicture p;
        misfit = take(sp, o, 0, 1000, p);
    }
    const bool saidBoth = count_in_log("has no stand-in shown in the frame (a depth swapchain") == 1 &&
                          count_in_log("is not inside its swapchain: no generated frames") == 1;
    gate("eye_reasons", notShown == fg::Why::EyeNotShown && misfit == fg::Why::EyeMisfit && saidBoth,
         std::string("not_shown=") + fg::why_text(notShown) + " misfit=" + fg::why_text(misfit) +
             " both_said=" + n(saidBoth),
         "one reason (and one text) for two causes");

    for (int e = 0; e < 2; ++e) {
        mod.motion[e] = texture(32, 24, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        mod.depth[e] = texture(32, 24, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    fg::SessionPicture sp;
    Output o;
    fg::Why why;
    DXGI_FORMAT motion = DXGI_FORMAT_UNKNOWN, depth = DXGI_FORMAT_UNKNOWN;
    {
        fg::FramePicture first;
        take(sp, o, 0, 1000, first);
        fg::FramePicture p;
        why = take(sp, o, 1, 2000, p);
        if (p.eye[0].outer.motion) motion = p.eye[0].outer.motion->GetDesc().Format;
        if (p.eye[0].outer.depth) depth = p.eye[0].outer.depth->GetDesc().Format;
    }
    idle();
    gate("typeless_copy",
         why == fg::Why::Complete && motion == DXGI_FORMAT_R16G16_FLOAT && depth == DXGI_FORMAT_R32_FLOAT &&
             debug_errors() == 0,
         std::string("frame=") + fg::why_text(why) + " copy_formats=" + std::to_string((int)motion) + "," +
             std::to_string((int)depth),
         "a typeless source's copy left typeless (or refused)");
    fg::release_picture(sp);
    for (int e = 0; e < 2; ++e) {  // (back to typed ones for the sections after)
        mod.motion[e] = texture(32, 24, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        mod.depth[e] = texture(32, 24, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    simqvfr::layer::game = nullptr;
}

// ---------------------------------------------------------------- a faulting mod, sizes that change

// `f` under a structured guard, as the engine's protect() runs it: false when it faulted.
template <class F>
bool guarded(F&& f) {
    __try {
        f();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// Whether another thread can take `m` now.
bool free_for_others(std::mutex& m) {
    bool free = false;
    std::thread t([&] {
        if (m.try_lock()) {
            free = true;
            m.unlock();
        }
    });
    t.join();
    return free;
}

void mod_fault() {
    printf(" a mod whose framegen_view faults\n");
    simqvfr::layer::game = &mod;
    bool caught = false, free = false, later = false;
    {
        fg::SessionPicture sp;
        Output o;
        fg::FramePicture p;
        mod.faults = true;
        caught = !guarded([&] { take(sp, o, 0, 1000, p); });
        mod.faults = false;
        free = free_for_others(sp.m);
        if (free) {  // (else the calls below would hang for good: the defect itself)
            fg::Input missing;
            fg::Why why;
            fg::picture_ready(sp, missing, why);
            fg::picture_submitted(sp, p, fence.Get(), 0, 0, 0, 0.0f, 1);
            fg::FramePicture q;
            later = take(sp, o, 1, 2000, q) == fg::Why::FirstFrame;
            idle();
            fg::release_picture(sp);
        }
    }
    gate("mod_fault", caught && free && later,
         "caught=" + n(caught) + " picture_lock_free=" + n(free) + " next_frame_taken=" + n(later),
         "a lock of ours left held by a fault in the mod: the presenter and the game would block for good");
    bool heldBefore = false;
    {
        fg::SessionPicture sp;
        Output o;
        fg::FramePicture p;
        fg::picture_gather_under_lock_for_tests(true);
        mod.faults = true;
        guarded([&] { take(sp, o, 0, 1000, p); });
        mod.faults = false;
        fg::picture_gather_under_lock_for_tests(false);
        heldBefore = !free_for_others(sp.m);
        if (heldBefore) sp.m.unlock();  // (this thread holds it: let go for the test's own end)
    }
    control("mod_fault", heldBefore, "the mod called under the picture's lock: left held=" + n(heldBefore));
    simqvfr::layer::game = nullptr;
}

// Faults while the copies are recorded (a mod's texture): each loses its slot and list, counted, and the shared list it
// left open is made again, so the next frame's copy is made; with all three lost the frames go on without copies (each
// shown twice), said once, never a stall. `keepList`: the control (the open list kept, as before).
struct Lost {
    int faulted = 0;
    bool free = false;
    fg::Why afterFirst = fg::Why::Complete, afterSecond = fg::Why::Complete, last = fg::Why::Complete;
    uint64_t lost = 0;
};
Lost fault_three(bool keepList) {
    fg::picture_keep_list_for_tests(keepList);
    simqvfr::layer::game = &mod;
    Lost r;
    {
        fg::SessionPicture sp;
        Output o;
        XrTime time = 1000;
        auto frame = [&](bool fault) {
            fg::FramePicture p;
            time += 1000;
            if (!fault) {
                const fg::Why why = take(sp, o, (int)(time / 1000) & 1, time, p);
                idle();  // (its copy done: its list free again; two of the three lists are lost to the faults)
                return why;
            }
            fg::picture_fault_in_copy_for_tests(true);
            r.faulted += !guarded([&] { take(sp, o, (int)(time / 1000) & 1, time, p); });
            fg::picture_fault_in_copy_for_tests(false);
            return fg::Why::Complete;
        };
        frame(false);  // (no frame before it)
        frame(true);
        r.afterFirst = frame(false);
        frame(true);
        r.afterSecond = frame(false);
        frame(true);
        r.free = free_for_others(sp.m);
        if (r.free) {
            r.last = frame(false);
            fg::log_picture(sp, 1.0);
        }
        r.lost = sp.counts.lostToFault;
        idle();
        fg::release_picture(sp);
    }
    fg::picture_keep_list_for_tests(false);
    simqvfr::layer::game = nullptr;
    return r;
}

void lost_slots() {
    printf(" copy slots lost to faults\n");
    const Lost r = fault_three(false);
    const bool saidOnce =
        count_in_log("of 3 lost to a fault while its copies were recorded (a mod's texture): none left") == 1;
    const bool counted = count_in_log("copy slots lost to a fault 3;") >= 1;
    gate("lost_slots",
         r.faulted == 3 && r.free && r.lost == 3 && r.afterFirst == fg::Why::Complete &&
             r.afterSecond == fg::Why::Complete && r.last == fg::Why::CopyNotMade && saidOnce && counted,
         "faults=" + std::to_string(r.faulted) + " lock_free=" + n(r.free) + " lost=" + n(r.lost) +
             " after_the_first=" + fg::why_text(r.afterFirst) + " after_the_second=" + fg::why_text(r.afterSecond) +
             " none_left=" + fg::why_text(r.last) + " said_once=" + n(saidOnce) + " in_the_line=" + n(counted),
         "a slot lost to a fault not counted, the open list blocking every later copy, or the frames stalled");
    const Lost c = fault_three(true);
    const int controlErrors = debug_errors();  // (the control's Reset of an open list: drained, not the next gate's)
    control("lost_slots", c.afterFirst != fg::Why::Complete,
            std::string("the list a fault left open kept: after_the_first=") + fg::why_text(c.afterFirst) +
                " debug_errors=" + std::to_string(controlErrors));
}

// Not a fault: a reservation still open (another caller between its reserve and its end) is refused and said, nothing
// counted as lost. And a FramePicture used for a second frame gives its first slot back.
void open_reservation_and_reuse() {
    printf(" an open reservation, a FramePicture used twice\n");
    simqvfr::layer::game = &mod;
    fg::SessionPicture sp;
    Output o;
    fg::Why second, refused;
    int held = 0;
    {
        fg::FramePicture p;
        take(sp, o, 0, 1000, p);
        take(sp, o, 1, 2000, p);  // (it holds a slot now)
        second = take(sp, o, 0, 3000, p);
        for (const std::shared_ptr<fg::CopySlot>& slot : sp.slots) held += slot ? slot->frames.load() : 0;
    }
    sp.reservedSlot = 0;  // (as a second caller would find it: open, no fault seen)
    {
        fg::FramePicture p;
        refused = take(sp, o, 1, 4000, p);
    }
    sp.reservedSlot = -1;
    const bool said = count_in_log("a copy asked for while another is being made") == 1;
    gate("open_reservation",
         second == fg::Why::Complete && held == 1 && refused == fg::Why::CopyNotMade && said &&
             sp.counts.lostToFault == 0,
         std::string("reused=") + fg::why_text(second) + " slots_held=" + std::to_string(held) +
             " open_reservation=" + fg::why_text(refused) + " said=" + n(said) + " lost=" + n(sp.counts.lostToFault),
         "a FramePicture's first slot dropped, or an open reservation taken for a fault");
    idle();
    fg::release_picture(sp);
    simqvfr::layer::game = nullptr;
}

// The session's end waits for the game queue's copies by their own fence; past the limit it keeps what they use.
void release_waits() {
    printf(" release with copies still queued\n");
    simqvfr::layer::game = &mod;
    double waitedMs = 0;
    int keptLines = 0;
    // (the session ends before this one, the faulted ones' included, kept nothing: their unsent values aren't awaited)
    const int keptBefore = count_in_log("copies not done in 2000 ms at the session's end");
    for (const bool letGo : {true, false}) {
        fg::SessionPicture sp;
        Output o;
        ComPtr<ID3D12Fence> hold;
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold));
        queue->Wait(hold.Get(), 1);
        {
            fg::FramePicture first, p;
            take(sp, o, 0, 1000, first);
            take(sp, o, 1, 2000, p);
        }
        std::thread later([&] {
            if (letGo) Sleep(300);
            if (letGo) hold->Signal(1);
        });
        const auto from = std::chrono::steady_clock::now();
        fg::release_picture(sp);
        if (letGo)
            waitedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        later.join();
        if (!letGo) {
            keptLines = count_in_log("copies not done in 2000 ms at the session's end") - keptBefore;
            hold->Signal(1);
        }
        idle();
    }
    const int errors = debug_errors();
    gate("release_waits", waitedMs >= 250 && waitedMs < 1900 && keptLines == 1 && keptBefore == 0 && errors == 0,
         "waited_ms=" + std::to_string((int)waitedMs) + " kept_past_the_limit=" + std::to_string(keptLines) +
             " kept_by_earlier_session_ends=" + std::to_string(keptBefore) + " debug_errors=" + std::to_string(errors),
         "the copies' objects let go under a copy still queued");
    simqvfr::layer::game = nullptr;
}

// Sizes that change every frame while the game queue is held behind a fence of the test's: every copy into a slot is
// still queued when the next frame makes that slot's textures again.
struct Resized {
    int copied = 0, errors = 0;
    uint64_t retired = 0, dropped = 0;
    size_t keptWhileHeld = 0, keptAfter = 0;
};
Resized resize_held(bool retire) {
    fg::picture_retire_for_tests(retire);
    // (sizes change every frame here on purpose: the live eyes' rule would show each such frame twice and copy nothing,
    // so it is set aside for this scene, which is about the copy slots' textures, not that rule)
    fg::Faults sizes;
    sizes.ignoreSizeChange = true;
    fg::set_faults(sizes);
    simqvfr::layer::game = &mod;
    for (int e = 0; e < 2; ++e) {
        mod.motion[e] = texture(1024, 768, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        mod.depth[e] = texture(1024, 768, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    Resized r;
    {
        fg::SessionPicture sp;
        Output o;
        ComPtr<ID3D12Fence> hold;
        device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold));
        queue->Wait(hold.Get(), 1);  // (nothing on the queue runs until the test lets it)
        XrTime time = 1000;
        for (int i = 0; i < 12; ++i) {
            mod.w = i % 2 ? 1024 : 992;
            mod.h = i % 2 ? 768 : 744;
            fg::FramePicture p;
            time += 1000;
            r.copied += take(sp, o, i & 1, time, p) == fg::Why::Complete;
        }
        r.keptWhileHeld = sp.retired.size();
        hold->Signal(1);
        idle();
        {
            fg::FramePicture p;
            take(sp, o, 0, time + 1000, p);  // (a reservation lets go of what is done)
        }
        r.keptAfter = sp.retired.size();
        r.retired = sp.counts.retired;
        r.dropped = sp.counts.droppedInFlight;
        idle();
        fg::release_picture(sp);
    }
    r.errors = debug_errors();
    mod.w = 32, mod.h = 24;
    for (int e = 0; e < 2; ++e) {
        mod.motion[e] = texture(32, 24, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        mod.depth[e] = texture(32, 24, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    fg::picture_retire_for_tests(true);
    fg::set_faults({});
    simqvfr::layer::game = nullptr;
    return r;
}

void sizes_in_flight() {
    printf(" sizes that change every frame while copies are queued\n");
    const Resized kept = resize_held(true);
    gate("copy_resize",
         kept.copied >= 2 && kept.retired > 0 && kept.keptWhileHeld > 0 && kept.keptAfter == 0 && kept.dropped == 0 &&
             kept.errors == 0,
         "copied=" + std::to_string(kept.copied) + " made_again=" + n(kept.retired) +
             " kept_while_the_queue_held=" + n(kept.keptWhileHeld) + " kept_after_it_ran=" + n(kept.keptAfter) +
             " debug_errors=" + std::to_string(kept.errors),
         "a texture let go while the game queue's copy into it was still queued, or never let go");
    const Resized dropped = resize_held(false);
    control("copy_resize", dropped.dropped > 0,
            "the old texture let go at once: let go while its copy was still queued=" + n(dropped.dropped) +
                " (kept alive by the test, so nothing reads freed memory)");
}

// ---------------------------------------------------------------- the dump

uint64_t file_bytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)
               ? ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow
               : 0;
}

void dump() {
    printf(" framegen_paced_dump\n");
    const OneEye one(DXGI_FORMAT_R8G8B8A8_UNORM, true);
    fg::FramePicture p;
    one.into(p);
    const std::wstring folder = simqvfr::log_directory() + L"\\framegen-paced-dump-";
    bool unsentWritten = true;
    {
        fg::Dump d;
        begin();
        d.record(device.Get(), list.Get(), p, 7);
        list->Close();  // never sent
        d.submitted(0);
        unsentWritten = !d.written() || GetFileAttributesW((folder + L"7").c_str()) != INVALID_FILE_ATTRIBUTES;
    }
    const bool unsentSaid = count_in_log("game frame 7's copies were not sent: nothing written") == 1;
    uint64_t colour = 0, text = 0;
    {
        fg::Dump d;
        begin();
        d.record(device.Get(), list.Get(), p, 8);
        const uint64_t value = send();
        d.submitted(value);
        d.write_when_done(fence->GetCompletedValue());
    }  // (its writer joined)
    colour = file_bytes(folder + L"8\\eye0_colour.bin");
    text = file_bytes(folder + L"8\\inputs.txt");
    gate("dump", !unsentWritten && unsentSaid && colour == 64 * 48 * 4 && text > 0 && debug_errors() == 0,
         "unsent_written=" + n(unsentWritten) + " unsent_said=" + n(unsentSaid) + " colour_bytes=" + n(colour) +
             " text_bytes=" + n(text),
         "buffers the GPU never filled written, or a sent dump not written");
}

// framegen_paced_d3d12_reactive: the mod's reactive mask through the hand-over into the warp's input (copied into a
// slot like its vectors, the mod's own texture), with its bits. Control: the switch off hands none.
void reactive_handover() {
    printf(" the reactive mask handed over\n");
    simqvfr::layer::game = &mod;
    for (int e = 0; e < 2; ++e)
        mod.reactive[e] = texture(32, 24, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_NONE,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    mod.reactiveBits = 0x01;
    const auto run = [&](bool on, int& bits) {
        fg::PictureSettings ps = fg::picture_settings();
        ps.reactive = on;
        fg::set_picture_settings(ps);
        fg::SessionPicture sp;
        Output o;
        ID3D12Resource* mask = nullptr;
        fg::Why why;
        {
            fg::FramePicture first;
            take(sp, o, 0, 1000, first);
            fg::FramePicture p;
            why = take(sp, o, 1, 2000, p);
            mask = p.eye[0].outer.reactive;
            bits = p.eye[0].outer.reactiveBits;
        }
        idle();
        fg::release_picture(sp);
        return std::make_pair(why, mask != nullptr);
    };
    int bitsOn = 0, bitsOff = 0;
    const auto [whyOn, maskOn] = run(true, bitsOn);
    const auto [whyOff, maskOff] = run(false, bitsOff);
    fg::PictureSettings ps = fg::picture_settings();
    ps.reactive = true;
    fg::set_picture_settings(ps);
    gate("reactive_handover", whyOn == fg::Why::Complete && maskOn && bitsOn == 0x01 && debug_errors() == 0,
         std::string("frame=") + fg::why_text(whyOn) + " mask_in=" + n(maskOn) + " bits=" + std::to_string(bitsOn),
         "the mod's reactive mask not handed to the warp");
    control("reactive_handover", whyOff == fg::Why::Complete && !maskOff,
            std::string("the switch off: frame=") + fg::why_text(whyOff) + " mask_in=" + n(maskOff));
    for (int e = 0; e < 2; ++e) mod.reactive[e].Reset();
    mod.reactiveBits = 0;
    simqvfr::layer::game = nullptr;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
        FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        check(false, "a WARP device");
        return test_result();
    }
    std::printf("debug layer: %s\n", debug ? "on" : "not installed");
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
    list->Close();
    logStart = read_text(simqvfr::log_file()).size();
    lease_ring();
    draw_failures(0.5f);
    draw_failures(-0.5f);  // Picture Perfect's pictures (framegen_mode=interpolate)
    reasons();
    dump();
    copies();
    eyes_and_formats();
    mod_fault();
    lost_slots();
    open_reservation_and_reuse();
    release_waits();
    sizes_in_flight();
    reactive_handover();
    return test_result();
}
