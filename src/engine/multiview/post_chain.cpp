// The game's post passes on slice 1, and the post chain off: the final pass fed from the scene colour's slice 1.
#include "engine/multiview/post_chain.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/rooms.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/pipelines.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_passes.h"
#include "engine/multiview/state_hooks.h"
#include "engine/multiview/barriers_debug.h"
#include "engine/multiview/focus_cull_passes.h"

namespace simqvfr::mv12 {
namespace impl {

// ---- F1b stage 1 (option A): the game's post passes made a second time on slice 1 ----
//
// A full-screen draw outside a stereo pass, or a dispatch, whose outputs are all room textures and whose room reads go
// through small descriptor tables is made again on slice 1 at the same coordinates (cut to the focus views' area):
// its targets through slice-1 views, each table that names a room texture remade in the tail of the game's heap with
// slice-1 views in place of the room ones (copied from the CPU-heap slot each descriptor came from, or made again from
// its record), a veil (the atlas at 1 / 2^k: bloom, blur levels made from the eyes) resampled per focus box into a
// texture of ours first. Never a pass with any other output: a histogram, a tile list, a buffer.
std::atomic<uint32_t> sourceHoldMs{2000};

// A resource of the game's released (its sentinel) or a room texture dropped: ours made for it retired.
void forget_post(ID3D12Resource* r) {
    std::vector<ComPtr<ID3D12Resource>> gone;
    {
        std::lock_guard<std::mutex> lock(post.lock);
        if (const auto it = post.veils.find(r); it != post.veils.end()) {
            gone.push_back(std::move(it->second->ours));
            post.veils.erase(it);
            bump(kVeilsRetired);
        }
        if (const auto it = post.hands.find(r); it != post.hands.end()) {
            gone.push_back(std::move(it->second->ours));
            post.hands.erase(it);
        }
    }
    for (auto& g : gone) bury(std::move(g));  // (lists recorded before may still read them)
}

// ---- the post chain off: the final pass fed from the stereo-drawn scene colour's slice 1 ----

// A stereo pass into the scene colour room ended (finish_pass): its slice 1's focus views copied into ours (a
// multisampled one resolved whole), from the state the pass left it in, on its own list; the last one before the final
// pass is what it reads. Never with the chain on or in the debug mode.
// MSAA (b): the multisampled depth room the stereo passes into the scene colour bind (its slice 1: the resolve's depth).
std::atomic<ID3D12Resource*> msaaDepthRoom{nullptr};
void scene_copy(List* l, ListState& s, ID3D12Resource* target) {
    if (!(opts.stages & kStagePost) || opts.postChain || opts.debugImage || !is_active() || !device ||
        target != post.sceneRoom.load(std::memory_order_relaxed))
        return;
    Room room;
    Geometry g;
    if (!room_of(target, &room) || !reader_geometry(s, g)) return;
    FocusAt at;  // (focus textures: the list's set's texture of the scene colour, at its size; else slice 1)
    if (!focus_at(s, target, room, at)) return;
    const bool ms = room.samples > 1;
    if (ms && s.dsRoomResource) msaaDepthRoom.store(s.dsRoomResource, std::memory_order_relaxed);  // (MSAA (b))
    const DXGI_FORMAT typed = readable(room.format);
    if (ms && (is_typeless(typed) || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)) {
        if (say(kSayScene, 16))
            logf("d3d12 multiview: post: scene copy of room %p (fmt %d, %u samples) not made: %s",
                 static_cast<void*>(target), static_cast<int>(room.format), room.samples,
                 ms && is_typeless(typed) ? "a multisampled typeless format with no typed member to resolve by"
                                          : "a resolve on a list that isn't a direct one");
        return;
    }
    D3D12_RESOURCE_DESC rd = real_desc(target);
    if (at.comp) rd.Width = at.w, rd.Height = at.h;  // (our copy the focus texture's size)
    ComPtr<ID3D12Resource> ours;
    {
        std::lock_guard<std::mutex> lock(post.sceneLock);
        const D3D12_RESOURCE_DESC& m = post.sceneMade;
        if (!post.sceneTex || m.Width != rd.Width || m.Height != rd.Height || m.Format != room.format) {
            const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                        0,
                                        rd.Width,
                                        rd.Height,
                                        1,
                                        1,
                                        room.format,
                                        {1, 0},
                                        D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                        D3D12_RESOURCE_FLAG_NONE};
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            ComPtr<ID3D12Resource> made;
            Own own;
            const uint64_t bytes = alloc_bytes(device.Get(), d);
            if (vram_room_for(device.Get(), bytes, kVramFinal)) {
                const HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSceneRest, nullptr,
                                                                   IID_PPV_ARGS(&made));
                vram_alive(SUCCEEDED(hr) ? made.Get() : nullptr, kVramFinal, bytes);
            }
            if (!made) {
                if (say(kSayScene, 16))
                    logf(
                        "d3d12 multiview: post: scene copy texture %llux%u fmt %d not made (the memory guard, or "
                        "refused): the final pass stays single",
                        static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format));
                return;
            }
            bury(std::move(post.sceneTex));  // (lists recorded before may still read it)
            post.sceneTex = made;
            post.sceneMade = d;
            logf(
                "d3d12 multiview: post: scene copy: our texture %llux%u fmt %d made for room %p (%u sample(s)): the "
                "final pass's colour inputs read from it",
                static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
                static_cast<void*>(target), room.samples);
        }
        ours = post.sceneTex;
    }
    struct {
        ID3D12Resource* resource;
    } store{at.resource};
    const UINT second = at.sub;
    const D3D12_RESOURCE_STATES srcOp = ms ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE,
                                dstOp = ms ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_RESOURCE_BARRIER to[2] = {}, back[2] = {};
    UINT nb = 0;
    if (!at.comp && s.debugState != srcOp) to[nb++].Transition = {store.resource, second, s.debugState, srcOp};
    to[nb++].Transition = {ours.Get(), 0, kSceneRest, dstOp};
    for (UINT i = 0; i < nb; ++i) {
        back[i] = to[i];
        std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{store.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = second;
    const D3D12_BOX box{
        0, 0, 0, static_cast<UINT>(std::min<uint64_t>(2ull * g.focusW, rd.Width)), std::min<UINT>(g.focusH, rd.Height),
        1};
    if (!safe_barriers(kSiteDebugCopy, to, nb) ||
        (ms ? !safe_resolve(kSiteDebugCopy, ours.Get(), 0, store.resource, second, typed)
            : !safe_copy(kSiteDebugCopy, dst, 0, 0, 0, src, &box)))
        return;
    {
        Own own;
        if (at.comp) comp_need(l, s, *at.comp, srcOp);  // (kCompRest again at the list's close)
        barrierOriginal(l, nb, to);
        if (ms)
            resolveOriginal(l, ours.Get(), 0, store.resource, second, typed);
        else
            copyRegionOriginal(l, &dst, 0, 0, 0, &src, &box);
        barrierOriginal(l, nb, back);
    }
    post.sceneCopied.store(target, std::memory_order_relaxed);
    post.sceneFrame.store(frames.load(), std::memory_order_relaxed);
    if (post.sceneEpoch.exchange(s.compEpoch, std::memory_order_relaxed) != s.compEpoch)
        logf("d3d12 multiview: post: scene copy now taken from room %p's %s (%llux%u)", static_cast<void*>(target),
             at.comp ? "focus texture" : "slice 1", static_cast<unsigned long long>(rd.Width), rd.Height);
    if (post.sceneCopies.fetch_add(1) < 2)
        logf(
            "d3d12 multiview: post: scene copy: room %p's slice 1 (fmt %d, %u sample(s)) %s into ours as its stereo "
            "pass ended",
            static_cast<void*>(target), static_cast<int>(room.format), room.samples,
            ms ? "resolved whole" : "copied (the focus views)");
}

// Focus quality: our texture of focus AA's output at the output's size (2 x outW by outH, `scene`'s format; a shader
// resource at rest), made or reused. Null with why (the memory guard, refused).
std::atomic<bool> upSceneForTests{false};  // (the tests' control: the deferred redraw reads the scene copy)
std::atomic<bool> upGameForTests{false};   // (the tests' control: the game's list publishes below DLAA too)
// Focus quality's publishing: our deferred list's eyes upscaled while it publishes (bit per eye; -1 elsewhere); the
// last second's images published below DLAA, and those held by why.
thread_local int deferredUpDone = -1;
std::atomic<uint64_t> upPublished{0}, upHeldGame{0}, upHeld[kUpHolds] = {};
// When an image was last published (GetTickCount64, any mode), and the longest gap between two since the last
// per-second line: the longest hold below DLAA.
std::atomic<uint64_t> upLastPubMs{0}, upLongestMs{0};
std::atomic<uint64_t> upCurrent{0};              // images of the current frame's own views published
std::atomic<bool> upHoldForeverForTests{false};  // (the tests' control: the old rule, held until both eyes)
UpLook up_look_now(bool below, bool both) {
    std::lock_guard<std::mutex> lock(upLookLock);
    if (!below) {  // (DLAA: the look starts over below it)
        upFallback = {};
        return UpLook::kUpscaled;
    }
    const bool was = upFallback.current;
    const UpLook look = up_fallback_step(upFallback, both, upHoldForeverForTests.load(std::memory_order_relaxed));
    if (upFallback.current != was && say(kSayUpLook, 16)) {
        if (was)
            logf(
                "d3d12 multiview: focus upscale: both eyes upscaled %u lists running: focus AA's output published "
                "again",
                kUpBackFrames);
        else
            logf(
                "d3d12 multiview: focus upscale: an eye not upscaled %u lists running: the current frame's own focus "
                "views published (stretched to the output's size by the final pass, no AA) until both eyes are "
                "upscaled %u lists running",
                kUpHoldFrames + 1, kUpBackFrames);
    }
    return look;
}
// Below DLAA the game list's final pass isn't drawn again (its image is never published): skipped so far; the tests'
// switches: the redraw kept (the comparison), the capture skipped with it (the control).
std::atomic<uint64_t> upFinalSkipped{0};
std::atomic<bool> upGameFinalForTests{false}, upCaptureSkipForTests{false};
ID3D12Resource* up_texture(const Geometry& g, ID3D12Resource* scene, const char*& why) {
    const D3D12_RESOURCE_DESC sd = scene->GetDesc();
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                2ull * g.outW,
                                g.outH,
                                1,
                                1,
                                sd.Format,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_NONE};
    std::lock_guard<std::mutex> lock(post.sceneLock);
    const D3D12_RESOURCE_DESC& m = post.upMade;
    if (post.upTex && m.Width == d.Width && m.Height == d.Height && m.Format == d.Format) return post.upTex.Get();
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> made;
    Own own;
    const uint64_t bytes = alloc_bytes(device.Get(), d);
    if (vram_room_for(device.Get(), bytes, kVramFinal)) {
        const HRESULT hr =
            device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSceneRest, nullptr, IID_PPV_ARGS(&made));
        vram_alive(SUCCEEDED(hr) ? made.Get() : nullptr, kVramFinal, bytes);
    }
    if (!made) {
        why = "focus upscale: our output texture not made (the memory guard, or refused)";
        return nullptr;
    }
    bury(std::move(post.upTex));  // (lists recorded before may still read it)
    post.upTex = made;
    post.upMade = d;
    post.upBytes.store(bytes, std::memory_order_relaxed);
    logf(
        "d3d12 multiview: focus upscale: our output texture %llux%u fmt %d made (%.1f MB): focus AA writes the focus "
        "views there at %ux%u each, the final pass in our deferred list reads it (the scene copy stays %ux%u)",
        static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format), bytes / (1024.0 * 1024.0),
        g.outW, g.outH, static_cast<unsigned>(sd.Width), sd.Height);
    return made.Get();
}

// focus_aa's deferred list reads its inputs from textures of ours, never from the game's rooms: the scene colour
// copy above (sceneTex), and the depth and vectors rooms' slice 1 copied the same way at the end of the stereo pass
// that drew them (on the game's list, from the state that pass left them in). Which rooms: the ones the last queued
// work took (aaRoleRoom). The vectors' copy notes the pipeline that drew them (its velocity encoding).
std::atomic<ID3D12Resource*> aaRoleRoom[3] = {};  // the rooms the last queued work took as colour, depth, vectors
thread_local ID3D12GraphicsCommandList* deferredRecording = nullptr;  // our deferred list while it's recorded
void depth_check_copy(List* l, ID3D12Resource* room, D3D12_RESOURCE_STATES st, const Room& info) {
    std::lock_guard<std::mutex> lock(depthCheck.lock);
    if (depthCheck.stage != 0 || !device) return;
    const D3D12_RESOURCE_DESC rd = real_desc(room);
    const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                rd.Width,
                                rd.Height,
                                1,
                                1,
                                DXGI_FORMAT_R32_FLOAT,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT}, rp{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1024, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    Own own;
    if (info.format != DXGI_FORMAT_R32_TYPELESS && info.format != DXGI_FORMAT_D32_FLOAT) return;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&depthCheck.eye))) ||
        FAILED(device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&depthCheck.readback))))
        return;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {room, subresource(0, 0, 0, info.mips, 2), st, D3D12_RESOURCE_STATE_COPY_SOURCE};
    D3D12_TEXTURE_COPY_LOCATION to{depthCheck.eye.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        from{room, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    from.SubresourceIndex = b.Transition.Subresource;
    if (st != D3D12_RESOURCE_STATE_COPY_SOURCE) barrierOriginal(l, 1, &b);
    copyRegionOriginal(l, &to, 0, 0, 0, &from, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    if (st != D3D12_RESOURCE_STATE_COPY_SOURCE) barrierOriginal(l, 1, &b);
    depthCheck.stage = 1;
}
void depth_check_log() {                              // (once a second: the readback, a few frames after its copies)
    std::lock_guard<std::mutex> lock(depthCheck.lock);
    if (depthCheck.stage != 2 || frames.load() < depthCheck.frame + 4) return;
    float v[2] = {};
    uint8_t* q = nullptr;
    if (SUCCEEDED(depthCheck.readback->Map(0, nullptr, reinterpret_cast<void**>(&q)))) {
        std::memcpy(&v[0], q, 4);
        std::memcpy(&v[1], q + 512, 4);
        depthCheck.readback->Unmap(0, nullptr);
    }
    logf(
        "d3d12 multiview: focus aa: depth check: the left eye's centre: the scene depth %.6f, the depth the game hands "
        "its upscaler (room %p) %.6f: %s",
        v[0], static_cast<void*>(depthCheck.gameDepth), v[1],
        std::fabs(v[0] - v[1]) < 1e-6f ? "the same (a copy, the same Z)" : "DIFFERENT (not a plain copy)");
    depthCheck.stage = 3;
    depthCheck.eye.Reset();
}
void role_copy(List* l, ListState& s, ID3D12Resource* room, int role) {
    Room info;
    Geometry g;
    if (!room_of(room, &info) || !reader_geometry(s, g) || !device) return;
    FocusAt at;  // (focus textures: the list's set's texture of the room, at its size; else slice 1)
    if (!focus_at(s, room, info, at)) return;
    D3D12_RESOURCE_DESC rd = real_desc(room);
    if (at.comp) rd.Width = at.w, rd.Height = at.h;  // (our copy the focus texture's size: a depth copies whole)
    const bool depth = (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const auto refuse = [&](const char* why) {
        if (say(kSayFocusAaRole, 8))
            logf("d3d12 multiview: focus aa: the %s room %p (fmt %d) not copied at its pass's end: %s",
                 role == 1 ? "depth" : "vectors", static_cast<void*>(room), static_cast<int>(info.format), why);
    };
    if (info.samples != 1) return refuse("multisampled");
    if (depth && (info.format == DXGI_FORMAT_R24G8_TYPELESS || info.format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                  info.format == DXGI_FORMAT_D24_UNORM_S8_UINT || info.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT))
        return refuse("a depth format with stencil (its planes aren't copied)");
    // Its state now: this list's barriers; else as bound (a render target, a writable depth view: the states D3D12
    // asks for while bound).
    D3D12_RESOURCE_STATES st{};
    if (at.comp) {
        st = D3D12_RESOURCE_STATE_COPY_SOURCE;  // (comp_need below: its state is this list's own)
    } else if (!state_in_list(s, room, 0, st)) {
        if (room == s.dsRoomResource)
            st = s.dsReadOnly ? D3D12_RESOURCE_STATE_DEPTH_READ : D3D12_RESOURCE_STATE_DEPTH_WRITE;
        else
            st = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (room == s.dsRoomResource && s.dsReadOnly) return refuse("a read-only depth view (its state isn't one)");
    }
    ComPtr<ID3D12Resource> ours;
    {
        std::lock_guard<std::mutex> lock(roleLock);
        RoleCopy& c = roleCopy[role];
        // (a depth texture's copy in the colour format of its family: R32F for D32 / R32_TYPELESS)
        const DXGI_FORMAT fmt = !depth ? info.format
                                : info.format == DXGI_FORMAT_D16_UNORM || info.format == DXGI_FORMAT_R16_TYPELESS
                                    ? DXGI_FORMAT_R16_UNORM
                                    : DXGI_FORMAT_R32_FLOAT;
        if (!c.tex || c.made.Width != rd.Width || c.made.Height != rd.Height || c.made.Format != fmt) {
            const D3D12_RESOURCE_DESC d{
                D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                0,
                rd.Width,
                rd.Height,
                1,
                1,
                fmt,
                {1, 0},
                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                // (the vectors: camera motion written into them, camera_motion)
                role == 2 ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
            const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            ComPtr<ID3D12Resource> made;
            Own own;
            const uint64_t bytes = alloc_bytes(device.Get(), d);
            if (vram_room_for(device.Get(), bytes, kVramFinal)) {
                const HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kSceneRest, nullptr,
                                                                   IID_PPV_ARGS(&made));
                vram_alive(SUCCEEDED(hr) ? made.Get() : nullptr, kVramFinal, bytes);
            }
            if (!made) return refuse("our texture not made (the memory guard, or refused)");
            bury(std::move(c.tex));
            c.tex = made;
            c.made = d;
            logf(
                "d3d12 multiview: focus aa: our %s copy %llux%u fmt %d made for room %p (focus_aa's input in its "
                "deferred list)",
                role == 1 ? "depth" : "vectors", static_cast<unsigned long long>(d.Width), d.Height,
                static_cast<int>(d.Format), static_cast<void*>(room));
        }
        ours = c.tex;
    }
    const UINT second = at.sub;
    D3D12_RESOURCE_BARRIER to[2] = {}, back[2] = {};
    UINT nb = 0;
    if (st != D3D12_RESOURCE_STATE_COPY_SOURCE)
        to[nb++].Transition = {at.resource, second, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
    to[nb++].Transition = {ours.Get(), 0, kSceneRest, D3D12_RESOURCE_STATE_COPY_DEST};
    for (UINT i = 0; i < nb; ++i) {
        back[i] = to[i];
        std::swap(back[i].Transition.StateBefore, back[i].Transition.StateAfter);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{at.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = second;
    // (a depth-stencil texture copies only whole; the vectors only their focus views)
    const D3D12_BOX box{
        0, 0, 0, static_cast<UINT>(std::min<uint64_t>(2ull * g.focusW, rd.Width)), std::min<UINT>(g.focusH, rd.Height),
        1};
    if (!safe_barriers(kSiteDebugCopy, to, nb) || !safe_copy(kSiteDebugCopy, dst, 0, 0, 0, src, depth ? nullptr : &box))
        return refuse("refused by the copy's validation");
    {
        Own own;
        if (at.comp) comp_need(l, s, *at.comp, D3D12_RESOURCE_STATE_COPY_SOURCE);  // (kCompRest again at the close)
        barrierOriginal(l, nb, to);
        copyRegionOriginal(l, &dst, 0, 0, 0, &src, depth ? nullptr : &box);
        barrierOriginal(l, nb, back);
    }
    if (role == 1 && log_debug() && !at.comp) depth_check_copy(l, room, st, info);
    std::lock_guard<std::mutex> lock(roleLock);
    RoleCopy& c = roleCopy[role];
    if (c.epoch != s.compEpoch)
        logf("d3d12 multiview: focus aa: our %s copy now taken from room %p's %s (%llux%u)",
             role == 1 ? "depth" : "vectors", static_cast<void*>(room), at.comp ? "focus texture" : "slice 1",
             static_cast<unsigned long long>(rd.Width), rd.Height);
    c.room = room;
    c.frame = frames.load(std::memory_order_relaxed);
    c.writer = s.gamePso;
    c.epoch = s.compEpoch;
}
// The depth: the scene's own depth target (the writable depth room a stereo pass into the scene colour binds), at the
// end of each such pass (the last one in the frame is the depth the scene ends with). Never the depth room the game
// hands its upscaler: that one is made from it by a pass (a copy or a hi-Z build) which, with the post chain off, is
// kept single, so its slice 1 holds no focus views at all. The vectors: their room, at the end of the stereo pass that
// drew it.
void role_copies(List* l, ListState& s) {
    if (!aa_auto() || !(opts.stages & kStagePost) || opts.postChain || !is_active()) return;
    ID3D12Resource* const vectorsRoom = aaRoleRoom[2].load(std::memory_order_relaxed);
    ID3D12Resource* const scene = post.sceneRoom.load(std::memory_order_relaxed);
    bool sceneBound = !scene;
    for (uint32_t i = 0; i < s.targetRoomsN; ++i) {
        ID3D12Resource* r = s.targetRooms[i];
        sceneBound = sceneBound || r == scene;
        if (r && r == vectorsRoom && r != s.dsRoomResource) role_copy(l, s, r, 2);
    }
    if (s.dsRoomResource && !s.dsReadOnly && sceneBound) role_copy(l, s, s.dsRoomResource, 1);
}

// At the final pass (the chain off): its input chosen among every 2D texture it reads, rooms or not (the most
// colour-like view format: with rooms for render targets and depth only, its colour input is a texture a compute pass
// wrote), the scene colour room chosen (pick_scene: the stereo passes' colour target that input descends from by the
// pass graph, else the most colour-like most drawn one; logged at each change), and our copy of its slice 1 when it
// was copied in the last 2 frames. Null, or why it stays single.
std::atomic<bool> finalRoomsOnly{false};  // (the tests' control: the input chosen among room reads only, as before)
std::atomic<bool> tailOff{false};         // (the tests' control: no display tail, as before)
// MSAA (msaa_focus_off): while the scene colour is multisampled and the final pass's input comes through a pass we
// don't make again by the chain (the game's resolve), the focus views take msaa_path's: (b) that resolve made again for
// them (msaa_again: our output, read by the final pass in place of the scene copy), (a) our box resolve (the scene
// copy), or off ([experiment] ace_multiview_msaa_focus=0). The resolve's compute shader's hash when seen.
std::atomic<bool> msaaFocusOff{false};
std::atomic<unsigned long long> msaaResolveCs{0};
std::atomic<int> msaaPathNow{kMsaaNone};
MsaaPath msaa_decide(ID3D12Resource* scene, ID3D12Resource* input, int how, const std::vector<const void*>& path) {
    Room room{};
    const uint32_t samples = scene && room_of(scene, &room) ? room.samples : 0;
    const bool allRooms = std::all_of(path.begin(), path.end(), [](const void* x) {
        return room_of(static_cast<ID3D12Resource*>(const_cast<void*>(x)));
    });
    const bool through = msaa_focus_off(samples, room_of(input), how == 1, allRooms);
    const bool fresh = msaaF.gameOut.load() == input && frames.load() <= msaaF.outFrame.load() + 2;
    const MsaaPath p = msaa_path(through, opts.msaaFocus, fresh);
    const bool off = p == kMsaaOff;
    if (msaaFocusOff.exchange(off) != off && off)
        logf(
            "d3d12 multiview: post: focus views off: the game's MSAA resolve (cs %016llx) feeds the final pass and "
            "ace_multiview_msaa_focus=0; scene colour %p at %u samples, the final pass's input %p (%s, %s); on again "
            "when the scene colour is single-sampled",
            msaaResolveCs.load(), static_cast<void*>(scene), samples, static_cast<void*>(input),
            room_of(input) ? "a room" : "not a room",
            how != 1   ? "no lineage to the scene colour"
            : allRooms ? "its lineage all rooms"
                       : "through a non-room pass");
    else if (!off && msaaPathNow.load() == kMsaaOff)
        logf("d3d12 multiview: post: focus views on again: the scene colour %p at %u sample(s) (%s)",
             static_cast<void*>(scene), samples, kMsaaPathNames[p]);
    if (msaaPathNow.exchange(p) != p && say(kSayMsaaPath, 64)) {
        std::string why;
        {
            std::lock_guard<std::mutex> lock(msaaF.lock);
            why = msaaF.why;
        }
        logf(
            "d3d12 multiview: post: msaa: the focus views get %s: scene colour %p at %u sample(s), the final pass's "
            "input %p (%s); %s",
            kMsaaPathNames[p], static_cast<void*>(scene), samples, static_cast<void*>(input),
            room_of(input) ? "a room" : "not a room",
            p == kMsaaGameResolve ? "the game's resolve made again on slice 1 this frame or last, its output ours"
            : p == kMsaaOff       ? "ace_multiview_msaa_focus=0"
            : p == kMsaaNone      ? "single-sampled, or the input through rooms only"
            : opts.msaaFocus == 1 ? "ace_multiview_msaa_focus=1"
            : !why.empty()        ? ("the game's resolve not made again: " + why).c_str()
                                  : "the game's resolve not made again in the last 2 frames (not recognised by "
                                    "structure: its msaa line says why)");
    }
    return p;
}
const char* final_scene(ID3D12Resource* const* reads, const DXGI_FORMAT* formats, uint32_t n, ID3D12Resource*& tex,
                        ID3D12Resource*& scene, ID3D12Resource*& input, const char* who) {
    tex = scene = input = nullptr;
    int inputRank = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (colour_rank(formats[i]) > inputRank) inputRank = colour_rank(formats[i]), input = reads[i];
    if (!input) return "it reads no colour 2D texture (nothing to feed from the scene colour)";
    std::vector<SceneCandidate> cands;
    AcquireSRWLockShared(&tallyLock);
    for (const auto* m : {&tallies, &talliesLast})
        for (const auto& [r, k] : *m) {
            Room room{};
            if (!room_of(r, &room)) continue;
            const auto it =
                std::find_if(cands.begin(), cands.end(), [&](const SceneCandidate& c) { return c.room == r; });
            if (it != cands.end())
                it->draws += k;
            else
                cands.push_back({r, room.format, k});
        }
    ReleaseSRWLockShared(&tallyLock);
    std::vector<const void*> path;
    const auto isCandidate = [&](const void* x) {
        return std::any_of(cands.begin(), cands.end(),
                           [&](const SceneCandidate& c) { return c.room == x && colour_rank(c.format) > 0; });
    };
    AcquireSRWLockShared(&graphLock);
    const void* anc = graph.ancestor(input, isCandidate, &path);
    ReleaseSRWLockShared(&graphLock);
    int how = 0;
    auto* pick = static_cast<ID3D12Resource*>(const_cast<void*>(pick_scene(cands, anc, how)));
    ID3D12Resource* was = post.sceneRoom.load(std::memory_order_relaxed);
    // (a frame whose graph lacks the path keeps the room the path named while it is still drawn: no flip)
    if (how == 2 && was && post.sceneHow.load() == 1 && isCandidate(was)) pick = was, how = 1;
    // (none this frame: the last one kept, so its copy is taken again as soon as its stereo passes return)
    if ((pick && (pick != was || how != post.sceneHow.load())) || (!pick && post.sceneHow.exchange(0) != 0)) {
        if (pick) post.sceneRoom.store(pick, std::memory_order_relaxed), post.sceneHow.store(how);
        if (say(kSaySceneRoom, 32)) {
            std::string route;
            for (size_t i = 0; i < path.size(); ++i) {
                Room nr{};
                char t[64];
                if (room_of(static_cast<ID3D12Resource*>(const_cast<void*>(path[i])), &nr))
                    std::snprintf(t, sizeof(t), "%sroom %p (fmt %d)", i ? " <- " : "", path[i],
                                  static_cast<int>(nr.format));
                else
                    std::snprintf(t, sizeof(t), "%s%p (not a room texture)", i ? " <- " : "", path[i]);
                route += t;
            }
            Room room{};
            const bool known = pick && room_of(pick, &room);
            logf(
                "d3d12 multiview: post: %s input %p (%s, fmt %d) chosen of %u 2D read(s); scene colour: %s %p "
                "(fmt %d, %u sample(s)) of %zu stereo-drawn colour target(s): %s",
                who, static_cast<void*>(input), room_of(input) ? "a room" : "not a room",
                static_cast<int>(real_desc(input).Format), n, pick ? "room" : "none", static_cast<void*>(pick),
                known ? static_cast<int>(room.format) : -1, known ? room.samples : 0, cands.size(),
                how == 1   ? ("the final pass's input descends from it (pass graph: " +
                              (route.empty() ? std::string("kept from an earlier frame") : route) + ")")
                                 .c_str()
                : how == 2 ? "fallback: no stereo-drawn colour target in the final pass's input lineage this frame "
                             "or last: the most colour-like format class, then the most focus draws"
                           : "no stereo pass drew a colour target this frame or last (the final pass stays single; "
                             "the last scene colour kept for when they return)");
        }
    }
    const MsaaPath msaa = pick ? msaa_decide(pick, input, how, path) : kMsaaNone;
    if (!pick) return "no colour render target drawn by the stereo passes this frame or last (no scene colour)";
    if (msaa == kMsaaGameResolve) {  // (b): the final pass reads our output of the game's resolve made again
        std::lock_guard<std::mutex> lock(msaaF.lock);
        if (msaaF.out) {
            tex = msaaF.out.Get();
            scene = pick;
            return nullptr;
        }
    }
    std::lock_guard<std::mutex> lock(post.sceneLock);
    if (!post.sceneTex || post.sceneCopied.load(std::memory_order_relaxed) != pick ||
        frames.load() > post.sceneFrame.load(std::memory_order_relaxed) + 2)
        return "the scene colour's slice 1 not copied in the last 2 frames (no stereo pass into it ended since)";
    tex = post.sceneTex.Get();
    scene = pick;
    return nullptr;
}

}  // namespace impl
}  // namespace simqvfr::mv12
