// What other files use from mask_scaled.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/view_records.h"
#include "engine/multiview/twins.h"
#include "engine/multiview/focus_textures.h"
#include "engine/multiview/live_eyes.h"
#include "engine/multiview/live_consts.h"
#include "engine/multiview/list_hooks.h"
#include "engine/multiview/census.h"
#include "engine/multiview/screen_masks.h"
#include "engine/multiview/mask_producers.h"

namespace simqvfr::mv12 {
namespace impl {

struct MaskOurs {
    ComPtr<ID3D12Resource> tex;
    // (its own RTV heap, written once when the texture is made, never again: a list recording elsewhere may be
    // binding it; buried with it)
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_RESOURCE_DESC made{};
    DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;  // the RTV's format
    uint64_t bytes = 0;                      // (the memory guard's count of ours, taken back when buried)
};
extern std::mutex maskOursLock;
extern std::unordered_map<ID3D12Resource*, MaskOurs> maskOurs;
extern std::vector<std::pair<uint64_t, ComPtr<ID3D12DescriptorHeap>>> maskHeapGrave;
extern std::unordered_set<ID3D12Resource*> maskNamed;
extern SRWLOCK maskForgetLock;
extern std::unordered_set<ID3D12Resource*> maskEverNamed;
extern std::vector<std::pair<ID3D12Resource*, const char*>> maskForget;
extern std::atomic<uint64_t> maskForgotten;
extern std::unordered_map<ID3D12Resource*, uint64_t> maskForgotAt;
extern std::atomic<bool> recordsForget;
inline void mask_note_named(ID3D12Resource* r) {  // (maskLock)
    if (!r) return;
    AcquireSRWLockExclusive(&maskForgetLock);
    maskEverNamed.insert(r);
    ReleaseSRWLockExclusive(&maskForgetLock);
}
inline void mask_forget_address(ID3D12Resource* r, const char* why) {
    AcquireSRWLockShared(&maskForgetLock);
    const bool named = maskEverNamed.count(r) != 0;
    ReleaseSRWLockShared(&maskForgetLock);
    if (!named || !recordsForget.load(std::memory_order_relaxed)) return;
    AcquireSRWLockExclusive(&maskForgetLock);
    if (maskEverNamed.erase(r)) maskForget.emplace_back(r, why);
    ReleaseSRWLockExclusive(&maskForgetLock);
}
void mask_forget_drain();
constexpr D3D12_RESOURCE_STATES kMaskOursRest =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
bool mask_ours_for(const Geometry& g, const PlainRtv& t, ComPtr<ID3D12Resource>& tex,
                   ComPtr<ID3D12DescriptorHeap>& heap, const char*& why);

// A plain target's producer refused (logged once a pipeline and reason).
inline void mask_plain_said(ListState& s, const char* why) {
    static SeenOnce<uint64_t, 64> plainSaid;
    const uint64_t key = reinterpret_cast<uint64_t>(s.gamePso) * 1099511628211ull ^ reinterpret_cast<uint64_t>(why);
    if (plainSaid.first(key) && say(kSayMaskPlain, 32))
        logf(
            "d3d12 multiview: screen masks: pipeline %p, a mask producer drawing the game's mask %p %llux%u (not a "
            "room), not made again into its focus view: %s",
            static_cast<void*>(s.gamePso), static_cast<void*>(s.maskRt.resource),
            static_cast<unsigned long long>(s.maskRt.w), s.maskRt.h, why);
}

// post_after: a full-screen draw over one eye of a target that isn't a room but holds both eyes at some scale of the
// atlas, once a read index has named that target (a mask in use: nothing is queued or drawn for any other pass). A
// mask producer's per-eye twin (queued at first sight) then draws that eye's focus view into our texture for the
// mask, with the producer's room reads remade from slice 1; the game's target, pipeline, tables, viewports, scissors
// and constants put back. False: not one (or refused: the log says why), the game's draw alone.
template <typename Again>
bool mask_plain_producer(List* l, ListState& s, Again again) {
    if (passing || ownCalls || !opts.screenMasks || !(opts.stages & kStagePerEye) || s.vpN != 1 || !s.gamePso ||
        prof::phase_eyes_only(s.profPhase) || !s.maskRt.resource || s.rootIndex == UINT32_MAX || !is_active() ||
        !opts.secondDraw)
        return false;
    Geometry g;
    int eye = 0;
    double scale[2];
    // (the list's geometry: with focus textures its set's size, drawn into ours of that size)
    if (!list_geometry(s, g) || !eye_of_scaled_viewport(g, s.vps[0], s.maskRt.w, s.maskRt.h, eye, scale)) return false;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        mask_forget_drain();
        if (!maskNamed.count(s.maskRt.resource)) return false;  // (no reader has named it: not a mask in use)
    }
    ID3D12PipelineState* twin = nullptr;
    bool refused = false;
    int writesUav = -1;
    if (per_eye_twin(s.gamePso, twin, refused, writesUav) != 2) return false;  // (queued: from a later frame on)
    const std::shared_ptr<const MaskInfo> masks = per_eye_masks(s.gamePso);
    if (!masks || !masks->producer) return false;
    if (prof::phase_no_masks(s.profPhase)) return mask_phase_skip(s), false;  // (the GPU profile's P6)
    const bool scaled = std::fabs(scale[0] - 1.0) > 1e-6 || std::fabs(scale[1] - 1.0) > 1e-6;
    const char* why = s.maskRtDepth                                    ? "a depth target bound with it: eye only"
                      : s.renderPass                                   ? "inside a render pass: eye only"
                      : writesUav == 1                                 ? "its shaders declare a UAV: eye only"
                      : l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ? "not a direct list: eye only"
                      : scaled && masks->readsPos != 0
                          ? "it reads SV_Position, which its twin maps at the atlas's scale, and draws at another: eye "
                            "only"
                          : nullptr;
    if (!why && writesUav < 0) {  // (not known from its shaders: its root signature and what is bound)
        const std::shared_ptr<const RootShape> shape = s.gfxRoot ? shape_of(s.gfxRoot) : nullptr;
        if (!shape || draw_may_write_uav(*shape, s.gfxTables, s.gfxUavSet))
            why = shape ? "its root signature binds a UAV (or the heap) and its shaders don't say: eye only"
                        : "its root signature wasn't seen made: eye only";
    }
    ComPtr<ID3D12Resource> ours;
    ComPtr<ID3D12DescriptorHeap> oursHeap;  // (held while recorded: another thread may make them again)
    Passing p;
    MaskSwaps swaps;
    // (its reads first: a producer refused there never gets a texture of ours; false: `why` says)
    if (!why && mask_producer_begin(l, s, *masks, swaps, why) && !mask_ours_for(g, s.maskRt, ours, oursHeap, why))
        for (uint32_t j = 0; j < swaps.n; ++j) gfxTableOriginal(l, swaps.param[j], {s.gfxTables[swaps.param[j]]});
    if (why) {
        mask_refused(s);
        mask_plain_said(s, why);
        return false;
    }
    if (say(kSayMaskProducer, 4))
        logf(
            "d3d12 multiview: screen masks: pipeline %p, a mask producer drawing the game's mask %p %llux%u (%.3f x "
            "%.3f of the atlas, the %s eye's viewport), made again into the %s eye's focus view in our texture %p",
            static_cast<void*>(s.gamePso), static_cast<void*>(s.maskRt.resource),
            static_cast<unsigned long long>(s.maskRt.w), s.maskRt.h, scale[0], scale[1], eye ? "right" : "left",
            eye ? "right" : "left", static_cast<void*>(ours.Get()));
    const uint32_t slot = opts.focusTextures ? list_slot(s) : frameSlot.load(std::memory_order_acquire);
    shift_slot_used(s, slot);
    const uint64_t timed = prof_begin(l, s);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {ours.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kMaskOursRest,
                    D3D12_RESOURCE_STATE_RENDER_TARGET};
    {
        Own own;
        l->ResourceBarrier(1, &b);
    }
    // (view 0, the eye's, culled: an empty scissor; the twin draws its focus view only, slice 0 of ours is never read)
    const D3D12_VIEWPORT v[2] = {s.vps[0], focus_viewport(g, eye, s.vps[0].MinDepth, s.vps[0].MaxDepth)};
    const D3D12_RECT r[2] = {{0, 0, 0, 0},
                             {static_cast<LONG>(v[1].TopLeftX), 0, static_cast<LONG>(v[1].TopLeftX + v[1].Width),
                              static_cast<LONG>(v[1].Height)}};
    const D3D12_CPU_DESCRIPTOR_HANDLE oursRtv = oursHeap->GetCPUDescriptorHandleForHeapStart();
    omOriginal(l, 1, &oursRtv, FALSE, nullptr);
    psoOriginal(l, twin);
    viewportsOriginal(l, 2, v);
    scissorsOriginal(l, 2, r);
    l->SetGraphicsRootConstantBufferView(s.rootIndex, per_eye_producer_cbv(slot, eye, swaps.unmapped));
    again();
    for (uint32_t j = 0; j < swaps.n; ++j) gfxTableOriginal(l, swaps.param[j], {s.gfxTables[swaps.param[j]]});
    l->SetGraphicsRootConstantBufferView(s.rootIndex, cbv(false));
    s.cbvSlot = UINT32_MAX;
    psoOriginal(l, s.gamePso);
    put_viewports(l, s, s.vpN, s.vps);
    if (s.scN) {
        put_scissors(l, s, s.scN, s.scs);
    } else {  // (none set by the game: its viewport's rectangle, as D3D12's default-less state needs one)
        const D3D12_RECT eyeRect{static_cast<LONG>(v[0].TopLeftX), static_cast<LONG>(v[0].TopLeftY),
                                 static_cast<LONG>(v[0].TopLeftX + v[0].Width),
                                 static_cast<LONG>(v[0].TopLeftY + v[0].Height)};
        put_scissors(l, s, 1, &eyeRect);
    }
    omOriginal(l, 1, &s.maskRtv, FALSE, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    {
        Own own;
        l->ResourceBarrier(1, &b);
    }
    prof::end(l, timed, prof::kMaskPlain);
    const uint64_t f = frames.load(std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(maskLock);
        Produced& pr = maskProduced[s.maskRt.resource];
        if (!pr.ref) pr.ref = s.maskRt.resource;  // (bound as a target on this list: alive; held from now on)
        pr.ours = ours;
        pr.oursFormat = s.maskRt.format;
        pr.frame = f;
        pr.epoch = s.compEpoch;
        pr.held = std::max(pr.held, f);
    }
    maskProducerDraws.fetch_add(1, std::memory_order_relaxed);
    return true;
}
uint64_t masks_frame(uint32_t next, uint32_t (&values)[32], const CompSet* set);

}  // namespace impl
}  // namespace simqvfr::mv12
