// ACE's focus views at the D3D12 level (quad/focus_images.h) by the replay probe (replay_probe.h). ACE's own replay
// switches ([experiment] replay_*: which passes are replayed, the diagnostics) are read here, not by the layer: they
// default on with the API path, and diagnostics that write pictures or time the GPU run only in a Detailed logs launch.
#include "focus_images.h"

#include "adapter.h"
#include "focus_quality.h"
#include "live_constants.h"
#include "live_eyes.h"
#include "live_exposure.h"
#include "fsr_live.h"
#include "live_fsr_trial.h"
#include "live_msaa_trial.h"

#include <windows.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../../engine/d3d12_multiview_logic.h"
#include "../../engine/framegen_wanted.h"
#include "../../engine/shader_dump.h"
#include "../../log.h"
#include "../../mod_api/mod.hpp"
#include "../../mod_api/mod_api.h"
static_assert(SQVFR_LIVE_HOLD_PASSES == 1 && SQVFR_LIVE_HOLD_MSAA == 2 && SQVFR_LIVE_HOLD_FSR == 3 &&
                  SQVFR_LIVE_HOLD_FRAMEGEN == 4 && SQVFR_LIVE_HOLD_DLSS_MODE == 5 && SQVFR_LIVE_HOLD_NO_DLSS == 6,
              "ace::live_eyes_hold_code's codes are the ABI's");
#include "../../probe/focus_ngx.h"
#include "../../probe/framegen_copy.h"
#include "../../probe/game_fsr.h"
#include "../../probe/game_fsr_focus.h"
#include "../../probe/game_fsr_live.h"
#ifdef SIM_QVFR_MOD_BUILD
#include "../../mod_api/core_shim.h"
#else
#include "../../mod_api/host_services.h"
#endif
#include "../game_notice.h"
#include "dlaa_notice.h"
#include "framegen_notice.h"
#include "fsr_focus.h"
#include "game_aa.h"
#include "focus_textures_notice.h"
#include "fingerprint_gate.h"
#include "live_focus_size.h"
#include "replay_mirror.h"
#include "replay_probe.h"
#include "screen_shadow.h"
#include "stereo_flag.h"

namespace ace {
namespace {

using simqvfr::FocusImage;
using simqvfr::FocusImagesStart;

UINT read_uint(const wchar_t* ini, const wchar_t* key, UINT def) { return GetPrivateProfileIntW(L"experiment", key, def, ini); }
// True: the player's ini has this [experiment] key (any value), so a default doesn't apply to it.
bool key_set(const wchar_t* ini, const wchar_t* key) {
    wchar_t v[8] = {};
    return GetPrivateProfileStringW(L"experiment", key, L"", v, 8, ini) > 0;
}

// [experiment] ace_multiview (1 by default; 0 the replay): the core's D3D12 multi-view service (SqvfrHost::d3d12_multiview) draws
// the focus views from ACE's own single-pass stereo draws instead of the replay. ace_multiview_debug=1: the compositor
// gets its debug image (the focus views from ACE's scene colour before its post, tonemapped by us).
const SqvfrD3D12MultiView* multiview_table() {
#ifdef SIM_QVFR_MOD_BUILD
    return sqvfr::d3d12_multiview(sqvfr_shim::bound_host());  // (null from a core before 2026-12-15: the replay runs)
#else
    return sqvfr::d3d12_multiview(&simqvfr::mod_api::host_table());
#endif
}
template <class T>
bool reaches(const SqvfrD3D12MultiView* t, T SqvfrD3D12MultiView::* field) {
    return sqvfr::reaches(t, field);  // (mod.hpp: read as far as the core's table's size)
}

struct Multiview {
    const SqvfrD3D12MultiView* table = nullptr;  // set when ace_multiview=1 and the service started
    bool framegen = false;  // the core supplies frame generation's inputs (start framegen=1, its entries reached)
    bool debug = false;
    bool post = false;                   // the focus image is ACE's final output (stage post)
    bool liveEyes = false;               // the core's live eyes offered (set_eye_region, drawn_eye_region)
    bool liveRegion = false;             // the core tells an evaluation's region (list_eye_region): ACE's DLAA served
    bool liveMsaaTrial = true;           // [experiment] ace_live_msaa_trial, 1 by default, live (live_msaa_trial.h)
    bool exposureFix = true;             // [experiment] ace_live_exposure_fix, 1 by default, live (live_exposure.h)
    bool exposureLog = false;            // [experiment] ace_live_exposure_log, 0 by default, live (live_exposure.h)
    std::wstring ini;                    // the launch's ini (its live keys read again: ace_live_msaa_trial)
    std::atomic<double> liveScale{1.0};  // the periphery share last asked (set_eye_scale), sent again on a hold change
    ace::LiveFocusSize size;             // the box and density the player asks (set_size and set_box, live)
    // ... and those the frames are drawn with: a size that changes the output waits for the one NGX budget (frame_end)
    ace::LiveFocusSize sent;
    bool sentSeen = false;
    ace::SizeRest sizeRest;   // a size that moves the output, sent once it stood kSizeRestMs (frame_end's thread)
    uint64_t sizeSentMs = 0;  // when a size that moved the output was last sent (the memory notice's cause)
    ace::LiveFocusSaid said;  // what the live focus size line last said
    float centre[2][2] = {};
    // Focus quality: the focus views' DLSS mode the player asks (set_size's render scale), sent once it rests.
    std::mutex modeLock;
    ace::FocusModeDebounce mode;  // (under modeLock)
};
Multiview mv;

// Stage 3 (ace_multiview_dlss): DLSS per focus view. NGX can't read a texture's second array slice, so after each of
// ACE's eye evaluations (focus_ngx's observer) that eye's focus view is copied out of slice 1 of the room textures its
// inputs came from (the core's focus_source and focus_copy) into textures of ours, upscaled by a feature of ours at
// DLAA with ACE's flags and presets, and handed back into slice 1 of the room texture ACE's output goes to
// (focus_hand_back), so ACE's post made on slice 1 reads it. DLAA only (ACE rendering at its output size).
using Microsoft::WRL::ComPtr;
struct FocusDlss {
    bool on = false;
    int jitterMode = 0;        // ace_multiview_dlss_jitter: 0 the eye's scaled, 1 our own sequence swapped in
    float drawnX = 0.5f;       // ace_multiview_dlss_jitter_x_percent: the share of x jitter ACE draws
    float sign[2] = {1, 1};    // ace_multiview_dlss_jitter_sign_x / _y: how a jitter moves the geometry (+1: with it)
    // ACE's evaluations run on its render threads, frame_end on the compositor's: the jitter's history and what the
    // frames recorded now were drawn with are handed over under this lock.
    std::mutex jitterLock;
    simqvfr::mv12::JitterHistory history;  // ACE's left eye's jitter as told, each evaluation
    float own[2] = {}, predicted[2] = {};  // what the frames recorded now were drawn with (mode 1)
    bool predictedKnown = false;
    uint64_t frame = 0;
    struct Eye {
        simqvfr::focus_ngx::Feature* feature = nullptr;
        unsigned w = 0, h = 0;
        ComPtr<ID3D12Resource> colour, depth, motion, output;
        D3D12_RESOURCE_STATES outputState = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bool reset = true;
        bool said = false;
        int refusedFormat = -1;  // a texture of ours NGX would read refused at this format (logged once, not retried)
    } eyes[2];
    // Textures and features replaced on a size or format change: a list recorded with them may not have run yet, so
    // they are released 64 of ACE's evaluations later (as focus_ngx's frame generation copies are).
    struct Retired {
        ComPtr<ID3D12Resource> texture;
        simqvfr::focus_ngx::Feature* feature = nullptr;
    };
    simqvfr::mv12::RetireQueue<Retired> retired;
};
FocusDlss fd;
constexpr uint64_t kRetireEvaluations = 64;

}  // namespace

// An NVIDIA adapter among DXGI's (asked once): only there can ACE run its DLSS, and so our observer after it.
static bool nvidia_adapter_present() {
    static const bool present = [] {
        Microsoft::WRL::ComPtr<IDXGIFactory1> f;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return true;  // (not known: as if it could run, as before)
        bool any = false;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
            DXGI_ADAPTER_DESC1 d{};
            if (SUCCEEDED(a->GetDesc1(&d)) && d.VendorId == 0x10DE) any = true;
        }
        simqvfr::logf("ace framegen: %s NVIDIA adapter among this PC's (DXGI): %s", any ? "an" : "no",
                      any ? "our observer after ACE's DLSS can run (frame generation's eyes from ACE's DLSS)"
                          : "ACE has no DLSS here, so ACE's FSR hand-over alone may give frame generation its eyes");
        return any;
    }();
    return present;
}

const SqvfrD3D12MultiView* multiview_framegen() {
    return mv.framegen && reaches(mv.table, &SqvfrD3D12MultiView::framegen_view) &&
                   reaches(mv.table, &SqvfrD3D12MultiView::framegen_caps)
               ? mv.table
               : nullptr;
}

namespace {

void dlss_once(int which, const char* line) {
    static bool said[8] = {};
    if (which >= 0 && which < 8 && !said[which]) {
        said[which] = true;
        simqvfr::log_line(line);
    }
}

DXGI_FORMAT dlss_view_format(DXGI_FORMAT f) {  // a texture of ours NGX makes views of: no typeless formats
    switch (simqvfr::mv12::format_family(f)) {
        case DXGI_FORMAT_R32_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16G16_TYPELESS:
            return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:
            return f;
    }
}

void retire_texture(ComPtr<ID3D12Resource>& t) {
    if (t) fd.retired.retire({std::move(t), nullptr}, simqvfr::focus_ngx::game_evaluations() + kRetireEvaluations);
    t.Reset();
}

// Ours of w x h in format f (made again on a change, the old one retired). False with a line once per format: a
// two-plane depth format, or one D3D12 refuses, would fail every eye.
bool dlss_texture(ID3D12Device* d, FocusDlss::Eye& me, ComPtr<ID3D12Resource>& t, unsigned w, unsigned h, DXGI_FORMAT f,
                  bool uav, D3D12_RESOURCE_STATES state) {
    if (t) {
        const D3D12_RESOURCE_DESC have = t->GetDesc();
        if (have.Width == w && have.Height == h && have.Format == f) return true;
    }
    if (me.refusedFormat == static_cast<int>(f)) return false;
    retire_texture(t);
    if (simqvfr::mv12::planar_format(f)) {
        me.refusedFormat = static_cast<int>(f);
        simqvfr::logf(
            "ace multiview: dlss: an input of format %d has two planes (depth and stencil): NGX gets no copy "
            "of it, no focus DLSS",
            static_cast<int>(f));
        return false;
    }
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                             0,
                             w,
                             h,
                             1,
                             1,
                             f,
                             {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN,
                             uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
    const HRESULT hr = d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&t));
    if (FAILED(hr)) {
        me.refusedFormat = static_cast<int>(f);
        simqvfr::logf(
            "ace multiview: dlss: our %ux%u texture of format %d refused (0x%08lx): no focus DLSS while it is", w, h,
            static_cast<int>(f), static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

void multiview_after_dlss(ID3D12GraphicsCommandList* l, const simqvfr::focus_ngx::EyeEval& e, int eye) {
    if (!fd.on || !mv.table || eye < 0 || eye > 1 || !l || !e.color || !e.depth || !e.motion || !e.output) return;
    for (FocusDlss::Retired& r : fd.retired.due(simqvfr::focus_ngx::game_evaluations()))
        if (r.feature) simqvfr::focus_ngx::release(r.feature);  // (its texture goes with `r`)
    float own[2], predicted[2];
    {
        std::lock_guard<std::mutex> lock(fd.jitterLock);
        if (eye == 0) fd.history.add(e.jitter[0], e.jitter[1]);
        std::memcpy(own, fd.own, sizeof(own));
        std::memcpy(predicted, fd.predicted, sizeof(predicted));
    }
    const simqvfr::focus_ngx::CreateInfo ci = simqvfr::focus_ngx::create_info();
    if (ci.seen && (ci.width != ci.outWidth || ci.height != ci.outHeight)) {
        dlss_once(0,
                  "ace multiview: dlss: ACE upscales (render below output): the focus views' DLSS runs only with "
                  "DLAA; the focus views pass its upscaler as drawn");
        return;
    }
    if (!reaches(mv.table, &SqvfrD3D12MultiView::focus_copy)) {
        dlss_once(4, "ace multiview: dlss: this core can't copy the focus views out (no focus_copy): no focus DLSS");
        return;
    }
    SqvfrD3D12MultiViewSource src[3] = {};
    ID3D12Resource* in[3] = {e.color, e.depth, e.motion};
    for (int i = 0; i < 3; ++i) {
        src[i].size = sizeof(SqvfrD3D12MultiViewSource);
        if (!reaches(mv.table, &SqvfrD3D12MultiView::focus_source) || !mv.table->focus_source(l, in[i], &src[i])) {
            dlss_once(1,
                      "ace multiview: dlss: an input of ACE's DLSS has no focus views the core can find (its line "
                      "above says which): no focus DLSS");
            return;
        }
        if (!src[i].stateFrom) {  // (never assumed: a wrong state is a debug layer error or a device removal)
            dlss_once(3,
                      "ace multiview: dlss: a room texture's state is known neither in ACE's DLSS list nor from a "
                      "closed list: no focus DLSS that frame (the core's line names it)");
            return;
        }
    }
    FocusDlss::Eye& me = fd.eyes[eye];
    const unsigned w = src[0].rect[eye][2], h = src[0].rect[eye][3];
    ComPtr<ID3D12Device> d;
    if (!w || !h || FAILED(l->GetDevice(IID_PPV_ARGS(&d)))) return;
    const D3D12_RESOURCE_STATES read =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const bool remade = me.w != w || me.h != h;
    if (remade) me.refusedFormat = -1;  // (a new size: a refused format tried again)
    ComPtr<ID3D12Resource>* ours[3] = {&me.colour, &me.depth, &me.motion};
    for (int i = 0; i < 3; ++i)
        if (!dlss_texture(d.Get(), me, *ours[i], w, h, dlss_view_format(static_cast<DXGI_FORMAT>(src[i].format)), false,
                          read))
            return;
    const DXGI_FORMAT outFormat = dlss_view_format(e.output->GetDesc().Format);
    if (remade || !me.output || me.output->GetDesc().Format != outFormat) {
        if (!dlss_texture(d.Get(), me, me.output, w, h, outFormat, true, D3D12_RESOURCE_STATE_COPY_SOURCE)) return;
        me.outputState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    if (remade || !simqvfr::focus_ngx::alive(me.feature)) {
        if (me.feature)  // (a list may still evaluate it: released 64 evaluations on)
            fd.retired.retire({nullptr, me.feature}, simqvfr::focus_ngx::game_evaluations() + kRetireEvaluations);
        bool overBudget = false;  // DLAA (render = output), ACE's flags and presets
        me.feature = simqvfr::focus_ngx::make(l, w, h, 0, 0, 0, &overBudget);
        me.w = w;
        me.h = h;
        me.reset = true;
        if (!me.feature && overBudget) {  // (the one NGX budget: tried again next frame, as a dead feature is)
            dlss_once(6, "ace multiview: dlss: our focus feature waits for the one NGX budget (focus dlss: budget:)");
            return;
        }
        if (!me.feature) {
            dlss_once(2, "ace multiview: dlss: NGX refused our focus feature (focus dlss: line above): no focus DLSS");
            return;
        }
    }
    // Each focus view out of its room texture's slice 1 into ours (the core moves slice 1 from its state and back, a
    // depth-stencil one through a stage of its own).
    int staged = 0;
    for (int i = 0; i < 3; ++i) {
        const int copied = mv.table->focus_copy(l, &src[i], eye, ours[i]->Get(), static_cast<int32_t>(read));
        if (!copied) {
            dlss_once(5,
                      "ace multiview: dlss: a focus view wasn't copied out (the core's line says why): no focus "
                      "DLSS that frame");
            return;
        }
        staged |= copied == 2 ? 1 << i : 0;
    }
    // Our evaluation: the eye's jitter as the focus view drew it, ACE's vectors scaled into focus pixels.
    const float density[2] = {src[0].density[0], src[0].density[1]};
    const float eyeJ[2] = {e.jitter[0], e.jitter[1]};
    float told[2];
    simqvfr::mv12::focus_told_jitter(fd.jitterMode, eyeJ, own, predicted, fd.drawnX, density, told);
    simqvfr::focus_ngx::Inputs inputs;
    inputs.color = me.colour.Get();
    inputs.depth = me.depth.Get();
    inputs.motion = me.motion.Get();
    inputs.output = me.output.Get();
    inputs.exposure = e.exposure;
    inputs.width = w;
    inputs.height = h;
    inputs.jitter[0] = told[0];
    inputs.jitter[1] = told[1];
    inputs.motionScale[0] = e.motionScale[0] * density[0];
    inputs.motionScale[1] = e.motionScale[1] * density[1];
    inputs.game = &e;
    inputs.reset = me.reset || e.reset != 0;
    D3D12_RESOURCE_BARRIER ob{};
    ob.Transition = {me.output.Get(), 0, me.outputState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    if (me.outputState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) l->ResourceBarrier(1, &ob);
    const bool evaluated = simqvfr::focus_ngx::evaluate(l, me.feature, inputs);
    ob.Transition = {me.output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &ob);
    me.outputState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (!evaluated) return;
    me.reset = false;
    const int handed = reaches(mv.table, &SqvfrD3D12MultiView::focus_hand_back)
                           ? mv.table->focus_hand_back(l, e.output, eye, me.output.Get(),
                                                       static_cast<int32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE))
                           : 0;
    if (!me.said) {
        me.said = true;
        auto traced = [](const SqvfrD3D12MultiViewSource& x) {
            return x.how == 1 ? "itself" : x.how == 2 ? "by copy" : x.how == 3 ? "by pass" : "by format";
        };
        simqvfr::logf(
            "ace multiview: dlss: eye %d's focus view upscaled by a feature of ours at DLAA %ux%u (inputs from room "
            "textures traced %s, %s, %s; states %s, %s, %s; depth %s); jitter %s, told %.3f,%.3f for ACE's %.3f,%.3f "
            "(density %.2f x %.2f); MV scale %.2f,%.2f; output %s",
            eye, w, h, traced(src[0]), traced(src[1]), traced(src[2]),
            src[0].stateFrom == 1 ? "in the list" : "carried", src[1].stateFrom == 1 ? "in the list" : "carried",
            src[2].stateFrom == 1 ? "in the list" : "carried",
            staged & 2 ? "copied whole into the core's stage first" : "copied directly",
            fd.jitterMode ? "ours swapped in (ace_multiview_dlss_jitter=1)" : "the eye's, scaled (mode 0)", told[0],
            told[1], e.jitter[0], e.jitter[1], density[0], density[1], inputs.motionScale[0], inputs.motionScale[1],
            handed == 1   ? "put into ACE's output's slice 1"
            : handed == 2 ? "waits for ACE's next pass that reads its output (or its copy into a room texture)"
                          : "NOT handed back (the core's line says why)");
    }
}

// [experiment] focus_aa_dlss=1 (with focus_aa=1): our DLSS as the core's focus_aa upscaler, FSR its fallback. The core
// calls it where ACE copies its DLSS output into its room, under its own-calls scope and lock, with exact states only.
// make() and evaluate() as the replay route uses them; ACE's settings only from its evaluation of that eye in the same
// list, its exposure copied into ours where this list's barriers say its state; our features made on a list of our own
// on ACE's queue and used only once that list has completed (checked on the CPU), never inside ACE's NGX call.
struct StrictDlss {
    bool on = false;
    float drawnX = 0.5f;  // the share of ACE's x jitter it draws (ace_multiview_dlss_jitter_x_percent): the cross-check
    std::mutex lock;                   // the callback (the core's lock held) against start()
    ComPtr<ID3D12CommandQueue> queue;  // ACE's presenting queue (start)
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;  // our last creation list's
    struct Eye {
        simqvfr::focus_ngx::Feature* feature = nullptr;  // in use
        simqvfr::focus_ngx::Feature* pending = nullptr;  // made, its creation list not completed yet
        uint64_t readyAt = 0;                            // ... the fence value that completes it
        unsigned w = 0, h = 0;                           // the size of `feature` (or `pending`)
        uint64_t retryAfter = 0, retryLife = 0;          // a refused creation: not again before (or a new lifetime)
        bool reset = true, said = false;
        unsigned ow = 0, oh = 0;  // focus quality: the output size of `feature` (or `pending`)
        ace::FeatureKey live, waiting;  // (what `feature` and `pending` were made for: sizes, preset, ACE's flags)
        ace::KeyRest rest;              // a new output size at DLAA made once it rests (kOutputRestMs)
        ace::FeatureKey premade;        // (ace_focus_dlss_premake) the size to come's feature made ahead, on the shelf
    } eyes[2];
    // Replaced: a spare per key and eye kept to be taken again (focus quality), the rest released 64 of ACE's
    // evaluations later.
    ace::FeatureShelf<simqvfr::focus_ngx::Feature*> old;
    // Focus quality: our features made, taken again off the shelf and released (each logged), and the share whose
    // feature NGX refused (the frames then carry DLAA, the full size, until another share is asked; 0: none).
    uint64_t made = 0, reused = 0, released = 0;
    std::atomic<float> refusedShare{0.0f};
    // The share the player asked that waits for the one NGX budget (the mode in use still drawn; 0: none), and which
    // limit holds it (1 this minute's, 2 this session's): the headset menu says so.
    std::atomic<float> waitShare{0.0f};
    std::atomic<int> waitWhy{0};
    std::atomic<int> sizeWaitWhy{0};  // the same for a live focus size that waits (the size before still drawn)
    std::atomic<bool> jointWait{false};  // ... the size and the mode wait together, for one pair (the menu: +8)
    // The share already sent whose features the session's budget can't make any more: the frames carry DLAA (always
    // reachable) until another share is asked, never the loop of a hold, plain views and the gate's backoff (0: none).
    std::atomic<float> sessionHeldShare{0.0f};
    ace::BakeDebounce bake;           // the preset and ACE's flags a creation bakes in, rested
    uint64_t memoryCheckMs = 0;       // video memory last looked at (4 a second at most)
    bool probe = false;               // [experiment] ace_focus_dlss_probe (off by default): optimal_probe asked
    std::atomic<bool> premake{true};  // [experiment] ace_focus_dlss_premake (1 by default, live): made ahead
    bool memoryShort = false;         // ... over 90% of the OS's budget then: no spares, the old let go first
    // The mode sent whose feature waits for the one NGX budget at its creation (0: none): the menu says "(waits)".
    std::atomic<float> makeWaitShare{0.0f};
};
StrictDlss sd;
constexpr uint64_t kRetryEvaluations = 600;  // a refused creation tried again ~5 s later (or after an NGX shutdown)

// [experiment] ace_focus_fsr (on by default; fsr_focus.h): ACE's own FSR upscale dispatches, as the FSR hook's observer reads them
// after AMD's call returned, handed to the core's focus AA (its FSR on that eye's focus view) while ACE's FSR is at
// Native AA. The dispatches come on ACE's render threads; the menu's and notice's reads a few times a second.
struct FsrFocusHand {
    bool on = false;
    float drawnX = 0.5f;  // the share of ACE's x jitter it draws (ace_multiview_dlss_jitter_x_percent, as for DLSS)
    // ace_focus_fsr_jitter_flip (0): ACE's FSR jitter as told is the one it draws (the core's measured jitter from the
    // drawn projections equals it); 1 negates it, the sign before (measured the exact negation of told, both axes).
    float sign = 1.0f;
    uint32_t flipKey = 0;  // (the key as read, for the start line)
    std::mutex lock;      // the eye book
    simqvfr::game_fsr::EyeBook book;
    std::atomic<uint64_t> upscales{0}, handed{0};
    std::atomic<bool> lastBelow{false};              // the last dispatch ran below Native AA
    std::atomic<uint8_t> said[3] = {255, 255, 255};  // the last decision logged, per eye (2: no eye)
    std::atomic<uint32_t> lines{0};
    uint32_t eyeLines = 0;  // the eye lines of a session (under `lock`)
};
FsrFocusHand ff;
// ACE's FSR is the focus views' upscaler now (its dispatches handed at Native AA, no DLSS of ACE's evaluating), and
// the handover's state for the menu (game_aa.h FsrFocus), both from no_dlss_check.
std::atomic<bool> fsrUpscales{false};
std::atomic<uint8_t> fsrFocusNow{static_cast<uint8_t>(ace::FsrFocus::kOff)};
constexpr uint32_t kFsrDecisionLines = 40,
                   kFsrEyeLines = 24;  // the decision lines of a session (each once it changes, per eye)

void strict_once(int which, const char* line) {
    static bool said[16] = {};
    if (which >= 0 && which < 16 && !said[which]) {
        said[which] = true;
        simqvfr::log_line(line);
    }
}
void strict_decline(const char* why, int eye) {  // (FSR does this focus view; the first few logged)
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 12)
        simqvfr::logf("ace multiview: focus dlss: eye %d declined (FSR this frame): %s", eye, why);
}
// A decline while our feature is knowingly on the way: the core's focus-texture set doesn't count it against its first
// hand-back (a core before focus_upscale_wait: its 1 s rule as it was).
void strict_waits(int eye, int why) {
    if (reaches(mv.table, &SqvfrD3D12MultiView::focus_upscale_wait) && mv.table->focus_upscale_wait)
        mv.table->focus_upscale_wait(eye, why);
}
void strict_retire(simqvfr::focus_ngx::Feature* f, int eye, const ace::FeatureKey& key, uint64_t readyAt = 0) {
    // (video memory short: no spare kept, released after its lists' window as any retired feature)
    if (f && sd.memoryShort) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 8)
            simqvfr::logf(
                "ace multiview: focus dlss: eye %d: a replaced feature %ux%u -> %ux%u not kept as a spare: video "
                "memory over 90%% of the budget (released after its lists' window)",
                eye, key.w, key.h, key.ow, key.oh);
    }
    sd.old.retire(f, eye, key, simqvfr::focus_ngx::game_evaluations(), readyAt, !sd.memoryShort);
}
// What a creation bakes in now besides the sizes: the focus preset override, ACE's create flags, its presets' hash.
void bake_now(int& preset, int& flags, uint32_t& gamePresets) {
    const simqvfr::focus_ngx::CreateInfo c = simqvfr::focus_ngx::create_info();
    preset = simqvfr::focus_ngx::focus_preset();
    flags = c.seen ? c.flags : -1;
    gamePresets = 2166136261u;  // (FNV-1a of the game's presets, 0 with our override)
    for (int i = 0; i < 6; ++i) gamePresets = (gamePresets ^ (c.presetSet[i] ? c.presets[i] + 1u : 0u)) * 16777619u;
    if (preset > 0) gamePresets = 0;
}
// The key a call asks for now (its sizes; preset and flags once a change of them rested): kept up to date each call.
// `settling`: a bake change not rested yet (the size to come's key is asked with the same: ace::premake_step).
ace::FeatureKey strict_want(unsigned w, unsigned h, unsigned ow, unsigned oh, const ace::FeatureKey& have,
                            bool& settling) {
    int preset = 0, flags = -1;
    uint32_t gamePresets = 0;
    bake_now(preset, flags, gamePresets);
    const ace::FeatureKey was = sd.bake.rested;
    settling = ace::bake_step(sd.bake, preset, flags, gamePresets, GetTickCount64());
    if (!settling && !(was == sd.bake.rested) && sd.bake.seen)
        simqvfr::logf(
            "ace multiview: focus dlss: the focus preset or ACE's DLSS flags changed (preset %d -> %d, flags 0x%x -> "
            "0x%x), rested: our features made again as they're next used (through the one budget)",
            was.preset, sd.bake.rested.preset, static_cast<unsigned>(was.flags),
            static_cast<unsigned>(sd.bake.rested.flags));
    return ace::wanted_key(w, h, ow, oh, sd.bake, settling, have);
}

// What became of a creation: made, our creation list still running, or not made: no queue or list of ours yet (not
// NGX's doing), sizes no DLSS mode takes (NGX not asked), or NGX refused it (its line says why).
enum class StrictMade { kMade, kBusy, kNoQueue, kOurList, kNotAMode, kNgxRefused, kBudget, kBudgetSession };
// Our feature for one focus view, made on our own list on ACE's queue.
simqvfr::focus_ngx::Feature* strict_make(ID3D12Device* d, unsigned w, unsigned h, unsigned ow, unsigned oh,
                                         uint64_t& readyAt, StrictMade& how) {
    how = StrictMade::kNoQueue;
    if (!sd.queue) return nullptr;
    how = StrictMade::kOurList;
    if (!sd.allocator &&
        (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sd.allocator))) ||
         FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, sd.allocator.Get(), nullptr,
                                     IID_PPV_ARGS(&sd.list))) ||
         FAILED(sd.list->Close()) || FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&sd.fence))))) {
        sd.allocator.Reset();
        sd.list.Reset();
        sd.fence.Reset();
        return nullptr;
    }
    if (sd.fence->GetCompletedValue() < sd.fenceValue) return how = StrictMade::kBusy, nullptr;
    const char* notMode = nullptr;
    if (simqvfr::mv12::upscale_pair(w, h, ow, oh, notMode) == simqvfr::mv12::UpscalePair::kNone)
        return how = StrictMade::kNotAMode, nullptr;
    simqvfr::focus_ngx::BudgetWait bw = simqvfr::focus_ngx::BudgetWait::kNone;
    if (!simqvfr::focus_ngx::creation_budget(1, "a focus view's feature", false, &bw, w == ow && h == oh, true))
        return how = bw == simqvfr::focus_ngx::BudgetWait::kSession ? StrictMade::kBudgetSession : StrictMade::kBudget,
               nullptr;  // (waits: not a refusal)
    if (FAILED(sd.allocator->Reset()) || FAILED(sd.list->Reset(sd.allocator.Get(), nullptr))) return nullptr;
    // (DLAA at ow x oh = w x h, else the mode by both sizes; ACE's flags, presets)
    bool overBudget = false;
    simqvfr::focus_ngx::Feature* f = simqvfr::focus_ngx::make(sd.list.Get(), w, h, 0, ow, oh, &overBudget);
    const HRESULT closed = sd.list->Close();
    if (FAILED(closed)) {  // (nothing submitted: the feature's creation never runs)
        simqvfr::logf("ace multiview: focus dlss: our creation list didn't close (0x%08lx): no feature",
                      static_cast<unsigned long>(closed));
        simqvfr::focus_ngx::release(f);
        return nullptr;
    }
    how = f ? StrictMade::kMade : overBudget ? StrictMade::kBudget : StrictMade::kNgxRefused;
    if (!f) return nullptr;
    ID3D12CommandList* lists[] = {sd.list.Get()};
    sd.queue->ExecuteCommandLists(1, lists);
    sd.queue->Signal(sd.fence.Get(), ++sd.fenceValue);
    readyAt = sd.fenceValue;
    return f;
}

// The observer (after each of ACE's DLSS evaluations, NGX's call returned): the core's focus_aa armed for the next
// command ACE records on that list, outside the call, whatever ACE then does with its output.
void strict_after_eval(ID3D12GraphicsCommandList* l, const simqvfr::focus_ngx::EyeEval& e, int eye) {
    if (!sd.on || !mv.table || !l || eye < 0 || eye > 1 || !e.color || !e.depth || !e.motion ||
        !reaches(mv.table, &SqvfrD3D12MultiView::focus_aa_after_upscaler))
        return;
    SqvfrFocusAaInputs in{sizeof(SqvfrFocusAaInputs)};
    in.list = l;
    in.eye = eye;
    in.colour = e.color;
    in.depth = e.depth;
    in.motion = e.motion;
    in.gameOutput = e.output;
    in.flags = SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_DEPTH_INVERTED;
    in.motionScale[0] = e.motionScale[0];
    in.motionScale[1] = e.motionScale[1];
    // ACE's own jitter as it draws it (eye render px: drawnX of what it tells NGX in x, all of y); the core's measured
    // one is its cross-check. Its exposure texture: the core copies it in its deferred list where its state is exact
    // (nothing of ours recorded on ACE's list).
    in.jitter[0] = e.jitter[0] * sd.drawnX;
    in.jitter[1] = e.jitter[1];
    in.exposure = e.exposure;
    // Frame generation's eye inputs (the core copies them here, at ACE's DLSS call): its DLSS bias mask as the reactive
    // mask (any of its flags held: dash screens, side cameras, mirror), and each input's subrect base as NGX had it.
    in.reactive = e.bias;
    in.reactiveBits = simqvfr::focus_ngx::kAceReactiveBits;
    const unsigned* bases[3] = {e.depthBase, e.motionBase, e.biasBase};
    for (int i = 0; i < 3; ++i) in.inputBase[i][0] = bases[i][0], in.inputBase[i][1] = bases[i][1];
    in.inputSize[0] = e.renderW;  // (the subrect NGX was given: ACE's render size, below the eye's when it upscales)
    in.inputSize[1] = e.renderH;
    const int32_t armed = mv.table->focus_aa_after_upscaler(&in);
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 2)
        simqvfr::logf("ace multiview: focus dlss: after ACE's DLSS evaluation of eye %d: the core's focus aa %s", eye,
                      armed ? "armed for ACE's next draw on that list" : "NOT armed (done already, or off)");
}

// The FSR hook's observer ([experiment] ace_focus_fsr, on by default): each of ACE's own FSR calls after AMD's function returned,
// on the thread recording ACE's list. A dispatch at Native AA whose context's eye its textures' names tell arms the
// core's focus AA for that eye on that list, as strict_after_eval does after ACE's DLSS. Nothing of ACE's call changes.
void fsr_live_forget(const void* context);  // (below)
void fsr_observe(const simqvfr::game_fsr::Seen& s) {
    namespace gf = simqvfr::game_fsr;
    if (!ff.on || !mv.table) return;
    if (s.kind == gf::Seen::kDestroy) {
        {
            std::lock_guard<std::mutex> hold(ff.lock);
            ff.book.forget(s.context);
        }
        fsr_live_forget(s.context);  // (live periphery: its last region goes with it)
        return;
    }
    if (s.kind == gf::Seen::kCreate) {
        const bool below = gf::below_native(true, s.maxRender, s.maxUpscale, {}, {}, {});
        simqvfr::logf("ace focus fsr: ACE's FSR context %p made to render up to %ux%u for %ux%u: %s", s.context,
                      s.maxRender.width, s.maxRender.height, s.maxUpscale.width, s.maxUpscale.height,
                      below ? "below Native AA (the focus views stop while it runs)"
                            : "Native AA (its dispatches handed to the core's focus AA)");
        return;
    }
    if (!s.dispatch) return;
    const gf::DispatchSnap& d = *s.dispatch;
    ff.upscales.fetch_add(1, std::memory_order_relaxed);
    const gf::Dimensions out{d.resources[6].width, d.resources[6].height};
    const bool below = gf::below_native(s.createKnown, s.maxRender, s.maxUpscale, d.render, d.upscaleSize, out);
    ff.lastBelow.store(below, std::memory_order_relaxed);
    // Which eye: from the textures' own names, decided again only when the context's textures change.
    int eye = -1;
    const void* const tex[gf::kNamedResources] = {d.resources[0].pointer, d.resources[1].pointer,
                                                  d.resources[2].pointer, d.resources[6].pointer};
    const auto name = [&](int i) { return gf::name_of(const_cast<void*>(tex[i])); };
    if (!below) {
        bool fresh = false, sayEye = false;
        const char* why = "the book of ACE's FSR contexts is full";
        const void* clash = nullptr;
        uint64_t reads = 0, hits = 0;
        {
            std::lock_guard<std::mutex> hold(ff.lock);
            if (gf::EyeBook::Entry* e = ff.book.decide(s.context, tex, name, fresh)) {
                eye = e->eye, why = e->why, clash = e->clashWith;
                // (a line when its decision changes, never for a remembered texture set: bounded for the session)
                sayEye = (e->loggedEye != eye || e->loggedClash != clash) && ff.eyeLines < kFsrEyeLines;
                if (sayEye) e->loggedEye = eye, e->loggedClash = clash, ++ff.eyeLines;
            }
            reads = ff.book.nameReads, hits = ff.book.setHits;
        }
        if (sayEye) {
            char eyeText[96];
            if (eye >= 0)
                std::snprintf(eyeText, sizeof(eyeText), "serves eye %d", eye);
            else if (clash)
                std::snprintf(eyeText, sizeof(eyeText), "serves no eye: it and context %p claim the same one", clash);
            else
                std::snprintf(eyeText, sizeof(eyeText), "serves no eye: which one can't be told");
            simqvfr::logf(
                "ace focus fsr: ACE's FSR context %p %s (%s: colour \"%s\", depth \"%s\", vectors \"%s\", output "
                "\"%s\")%s; texture sets named %llu, found again %llu",
                s.context, eyeText, why, name(0).c_str(), name(1).c_str(), name(2).c_str(), name(3).c_str(),
                eye >= 0 ? "" : "; its dispatches are not handed to the core", static_cast<unsigned long long>(reads),
                static_cast<unsigned long long>(hits));
        }
    }
    gf::CoreTold told;
    const bool valuesOk = gf::to_core(d.jitter, d.mvScale, ff.sign, ff.drawnX, told);
    ace::FsrHand h = ace::fsr_hand(below, eye, valuesOk);
    if (h == ace::FsrHand::kHanded) {
        const SqvfrFocusAaInputs in = ace::fsr_focus_inputs(d, eye, told);
        if (mv.table->focus_aa_after_upscaler(&in))
            ff.handed.fetch_add(1, std::memory_order_relaxed);
        else
            h = ace::FsrHand::kNotArmed;
    }
    // One line when an eye's decision changes (bounded for the session).
    const int slot = eye >= 0 ? eye : 2;
    if (ff.said[slot].exchange(static_cast<uint8_t>(h)) != static_cast<uint8_t>(h) &&
        ff.lines.fetch_add(1) < kFsrDecisionLines)
        simqvfr::logf(
            "ace focus fsr: ACE's FSR dispatch (ctx %p, eye %d, render %ux%u, output %ux%u, jitter told FSR "
            "%.4f,%.4f -> %.4f,%.4f eye px, vectors x %.3f,%.3f, %llu handed so far): %s",
            s.context, eye, d.render.width, d.render.height, out.width, out.height, d.jitter.x, d.jitter.y,
            told.jitter[0], told.jitter[1], told.motionScale[0], told.motionScale[1],
            static_cast<unsigned long long>(ff.handed.load()), ace::fsr_hand_name(h));
}

// Live periphery under ACE's FSR ([experiment] ace_live_fsr_trial, live_fsr_trial.h): the FSR hook's editor, before
// AMD's call on ACE's recording thread, decides each of ACE's FSR dispatches once (fsr_live.h): the core's scope that
// lets its passes through, and while live a copy told the region its list is drawn with (probe/game_fsr_live.h). With
// the key off (once the eyes are back at the launch size), nothing is edited and no scope opened: AMD gets ACE's
// description as it is.
bool live_region_of(ID3D12GraphicsCommandList* list, simqvfr::live_dlss::Region& out);  // (below)
bool line_budget(uint32_t& said, uint32_t cap, const char* kind);                       // (below)
struct FsrLive {
    bool installed = false;  // the editor set (ace_focus_fsr on, the core's list_eye_region)
    std::mutex lock;         // the book, and the lines' budget
    ace::FsrLiveBook book;
    uint32_t lines = 0;
};
FsrLive fl;
constexpr uint32_t kFsrLiveLines = 64;  // the editor's lines a session (then one line says the rest isn't logged)
bool fsr_live_key() {
    std::lock_guard<std::mutex> hold(fl.lock);
    return fl.book.wanted;
}
void fsr_live_forget(const void* context) {
    std::lock_guard<std::mutex> hold(fl.lock);
    fl.book.forget(context);
}
bool fsr_live_scope(void* list, bool open) {
    return mv.table && reaches(mv.table, &SqvfrD3D12MultiView::live_upscaler_scope) &&
           mv.table->live_upscaler_scope(list, open ? 1 : 0) == 1;
}
bool fsr_live_before(void* context, const simqvfr::game_fsr::DispatchSnap& d, bool heads,
                     simqvfr::game_fsr::DispatchDecision& out) {
    namespace ld = simqvfr::live_dlss;
    ld::Region r;
    const bool known = live_region_of(static_cast<ID3D12GraphicsCommandList*>(d.commandList), r);
    const bool asked = mv.liveScale.load() < 0.995;
    ld::Fix f;
    ace::FsrLiveNote note;
    bool say = false;
    {
        std::lock_guard<std::mutex> hold(fl.lock);
        out = fl.book.decide(context, known, r, d, heads, asked, GetTickCount64(), f, note);
        say = note != ace::FsrLiveNote::kNone && line_budget(fl.lines, kFsrLiveLines, "ace focus fsr: live region");
    }
    if (!say) return out.scope || out.edit;
    if (note == ace::FsrLiveNote::kNotHead)
        simqvfr::logf(
            "ace focus fsr: live region: ctx %p: its upscale description doesn't head ACE's chain: no copy, no scope; "
            "counted as region not known (the launch size held)",
            context);
    else if (note == ace::FsrLiveNote::kNotNative)
        simqvfr::logf(
            "ace focus fsr: live region: ctx %p: render %ux%u, upscale %ux%u: not the launch eye's native size "
            "(%ux%u): no edit, no scope (the launch size held)",
            context, d.render.width, d.render.height, d.upscaleSize.width, d.upscaleSize.height, r.launchW, r.launchH);
    else if (!f.region)
        simqvfr::logf("ace focus fsr: live region: ctx %p: the launch size %ux%u again: %s", context, r.launchW,
                      r.launchH,
                      f.setReset ? "reset once: FSR's history held the region's layout (AMD given a copy with reset "
                                   "1, ACE's jitter and scale as told); ACE's description as it is from the next one"
                                 : "ACE's FSR told as it tells it (its description handed to AMD as it is)");
    else
        simqvfr::logf(
            "ace focus fsr: live region: ctx %p: launch %ux%u -> live %ux%u (%.1f%% x %.1f%%): jitter told "
            "%.4f,%.4f -> %.4f,%.4f; vectors %s, MV scale %.6g,%.6g -> %.6g,%.6g; reset %d -> %d; render %ux%u as "
            "told (ACE's per-eye halves as it copied them); AMD given a copy, ACE's description untouched",
            context, r.launchW, r.launchH, r.w, r.h, r.fx() * 100, r.fy() * 100, d.jitter.x, d.jitter.y,
            f.setJitter ? f.jitter[0] : d.jitter.x, f.setJitter ? f.jitter[1] : d.jitter.y, ld::mv_unit_name(f.unit),
            d.mvScale.x, d.mvScale.y, f.setMv ? f.mvScale[0] : d.mvScale.x, f.setMv ? f.mvScale[1] : d.mvScale.y,
            d.reset ? 1 : 0, f.setReset ? f.reset : (d.reset ? 1 : 0), d.render.width, d.render.height);
    return out.scope || out.edit;
}
// The facts for live_fsr_trial.h's lift (live_inputs_now).
ace::LiveFsrFacts live_fsr_facts(int32_t gameAa, ULONGLONG now) {
    std::lock_guard<std::mutex> hold(fl.lock);
    return fl.book.facts(gameAa == SQVFR_GAME_AA_FSR_NATIVE, fl.installed,
                         reaches(mv.table, &SqvfrD3D12MultiView::live_upscaler_scope), now);
}

// The core's own shift is in the jitter it tells (focus quality below DLAA): ACE's alone no longer matches it.
bool core_shifted(const SqvfrFocusUpscale* in) {
    return in->size >= offsetof(SqvfrFocusUpscale, shift) + sizeof(in->shift) &&
           (in->shift[0] != 0.0f || in->shift[1] != 0.0f);
}

// The probe ([experiment] ace_focus_dlss_probe=1 only): NGX's optimal-settings answer (the render size it advises and the dynamic range) for each focus mode at
// the focus output in use, once a session, and again at a second output size: what one feature could serve if several
// modes shared it. A query through the callback NGX gave the game, on our feature's own parameters (put back after):
// no creation, no budget. A failed query is logged and nothing else. (Under sd.lock, before our evaluation: the
// feature isn't evaluated meanwhile.)
void optimal_probe(simqvfr::focus_ngx::Feature* f, unsigned ow, unsigned oh) {
    static unsigned done[2][2] = {};
    static int count = 0;
    if (count >= 2 || !ow || !oh || !simqvfr::focus_ngx::alive(f)) return;
    for (int i = 0; i < count; ++i)
        if (done[i][0] == ow && done[i][1] == oh) return;
    done[count][0] = ow, done[count][1] = oh, ++count;
    struct Mode {
        const char* name;
        int quality;  // NVSDK_NGX_PerfQuality_Value
    };
    static constexpr Mode kModes[] = {
        {"Ultra quality (77%)", 4}, {"Quality (67%)", 2}, {"Balanced (58%)", 1}, {"Performance (50%)", 0}, {"DLAA", 5}};
    std::string said;
    bool asked = false;
    for (const Mode& m : kModes) {
        simqvfr::focus_ngx::OptimalAnswer a;
        const bool answered = simqvfr::focus_ngx::optimal_query(f, ow, oh, m.quality, a);
        asked = asked || answered || a.result != 0;
        char t[160];
        if (answered)
            std::snprintf(t, sizeof(t), "%s: render %ux%u (dynamic %ux%u .. %ux%u)", m.name, a.w, a.h, a.minW, a.minH,
                          a.maxW, a.maxH);
        else
            std::snprintf(t, sizeof(t), "%s: %s (0x%08x)", m.name, a.result ? "refused" : "not asked",
                          static_cast<unsigned>(a.result));
        said += (said.empty() ? "" : "; ") + std::string(t);
    }
    simqvfr::logf(
        "ace multiview: focus dlss: probe %d (ace_focus_dlss_probe=1 asked for it): NGX's optimal settings for a %ux%u "
        "output (a query on our feature's parameters, put back after: no creation, no budget)%s: %s",
        count, ow, oh, asked ? "" : ", NGX's optimal-settings callback not seen", said.c_str());
}

int32_t strict_upscale(void*, const SqvfrFocusUpscale* in) {
    // (read as far as its size: gameList, appended later, only when the core's struct holds it)
    if (!in || in->size < offsetof(SqvfrFocusUpscale, gameList) || in->eye < 0 || in->eye > 1 || !in->list) return 0;
    // (ACE's FSR the upscaler now: the core's FSR does the focus views, our DLSS isn't asked to)
    if (fsrUpscales.load(std::memory_order_relaxed))
        return strict_decline("ACE's FSR is the focus views' upscaler now: the core's FSR does them", in->eye), 0;
    std::lock_guard<std::mutex> hold(sd.lock);
    auto* l = static_cast<ID3D12GraphicsCommandList*>(in->list);
    simqvfr::focus_ngx::EyeEval e;
    if (!simqvfr::focus_ngx::installed() || !simqvfr::focus_ngx::latest(in->eye, e))
        return strict_decline("no DLSS evaluation of ACE's seen yet", in->eye), 0;
    // Never inside ACE's NGX call (the stage-3 suspect): this trigger is ACE's output copy, expected after it returns.
    static std::atomic<int> placeLogged{0};
    const bool inside = simqvfr::focus_ngx::inside_evaluation();
    if (placeLogged.fetch_add(1) < 2)
        simqvfr::logf(
            "ace multiview: focus dlss: the core's trigger (ACE's output copy into its room) on thread %lu: %s",
            GetCurrentThreadId(),
            inside ? "INSIDE ACE's NGX evaluation (declined)"
                   : "after ACE's NGX evaluation returned (Streamline's own wrapper not visible to us)");
    if (inside) return strict_decline("inside ACE's NGX evaluation", in->eye), 0;
    // ACE's settings only from its evaluation of this eye in this same list and NGX lifetime (this frame's)
    // (the game's list the trigger was seen on: the core may record this on a list of its own before that one)
    const void* gameList = in->size >= offsetof(SqvfrFocusUpscale, gameList) + sizeof(in->gameList) && in->gameList
                               ? in->gameList
                               : in->list;
    if (e.list != gameList || e.lifetime != simqvfr::focus_ngx::lifetime())
        return strict_decline("ACE's evaluation of this eye isn't in this list (or before an NGX shutdown)", in->eye),
               0;
    if (std::fabs(e.motionScale[0] - 1.0f) > 1e-4f || std::fabs(e.motionScale[1] - 1.0f) > 1e-4f)
        return strict_decline("ACE's motion vector scale isn't 1,1 (the core's vectors assume ACE's are render px)",
                              in->eye),
               0;
    const simqvfr::focus_ngx::CreateInfo ci = simqvfr::focus_ngx::create_info();
    if (ci.seen && (ci.width != ci.outWidth || ci.height != ci.outHeight))
        return strict_decline("ACE upscales (render below output): DLAA only", in->eye), 0;
    // Replaced features released once ACE's lists that may still evaluate them have run (a spare kept longer).
    sd.old.release_due(simqvfr::focus_ngx::game_evaluations(), simqvfr::focus_ngx::alive,
                       [](simqvfr::focus_ngx::Feature* f) {
                           simqvfr::focus_ngx::release(f);
                           ++sd.released;
                           simqvfr::logf(
                               "ace multiview: focus dlss: a replaced feature released (%llu made, %llu taken again, "
                               "%llu released)",
                               static_cast<unsigned long long>(sd.made), static_cast<unsigned long long>(sd.reused),
                               static_cast<unsigned long long>(sd.released));
                       });
    StrictDlss::Eye& me = sd.eyes[in->eye];
    const uint64_t life = simqvfr::focus_ngx::lifetime(), now = simqvfr::focus_ngx::game_evaluations();
    // Video memory short (over 90% of the OS's budget): every spare let go at once (one a look kept a 200 MB spare
    // alive past the budget), none kept, and a new size's features wait for the old ones' release.
    if (const uint64_t ms = GetTickCount64(); ms >= sd.memoryCheckMs + 250) {
        sd.memoryCheckMs = ms;
        uint64_t used = 0, budget = 0;
        ComPtr<ID3D12Device> dev;
        const bool known =
            SUCCEEDED(l->GetDevice(IID_PPV_ARGS(&dev))) && simqvfr::focus_ngx::video_memory(dev.Get(), used, budget);
        const bool wasShort = sd.memoryShort;
        sd.memoryShort = known && !ace::spare_fits(used, budget);
        size_t shed = 0;
        while (sd.memoryShort && sd.old.shed_one(now)) ++shed;
        if (shed || sd.memoryShort != wasShort)
            simqvfr::logf(
                "ace multiview: focus dlss: video memory %s (%llu of %llu MB): %zu spare feature(s) let go (released "
                "after their lists' window), %s",
                sd.memoryShort ? "short" : "back under 90% of the budget", static_cast<unsigned long long>(used >> 20),
                static_cast<unsigned long long>(budget >> 20), shed,
                sd.memoryShort ? "no spares kept and a new size's features wait for the old ones' release"
                               : "spares kept again and new features made at once");
    }
    // A made feature in use only once its creation list has completed (so it ran before ACE's list, which ACE
    // submits after this call returns).
    const auto completed = [](uint64_t readyAt) {
        return !readyAt || (sd.fence && sd.fence->GetCompletedValue() >= readyAt);
    };
    if (me.pending && simqvfr::focus_ngx::alive(me.pending) && completed(me.readyAt)) {
        strict_retire(me.feature, in->eye, me.live);
        me.feature = me.pending;
        me.live = me.waiting;
        me.pending = nullptr;
        me.reset = true;
    }
    // Focus quality: the output size asked (a core before it: the input's, DLAA); the feature made again when either
    // size changes (the core's sizes change only once a new focus size or mode has settled), or what it bakes in (the
    // focus preset, ACE's flags) once their change rested.
    unsigned ow = 0, oh = 0;
    ace::upscale_out_size(*in, offsetof(SqvfrFocusUpscale, outHeight) + sizeof(in->outHeight), ow, oh);
    const ace::FeatureKey& have = me.pending ? me.waiting : me.live;
    bool settling = false;
    const ace::FeatureKey want = strict_want(in->width, in->height, ow, oh, have, settling);
    const bool sized = have == want;
    // The size the core draws next (focus_size_next, asked only with the key on: the core's hold of the size before
    // comes with it): its feature made now, while this size is still drawn, onto the shelf, so the switch takes it
    // ready; settled (0): the size drawn now is final, no rest needed for it; 2 or no entry: the rest as before.
    uint32_t next[4] = {};
    const bool premake = sd.premake.load(std::memory_order_relaxed);
    const int32_t answer = premake ? sqvfr::focus_size_next(mv.table, next) : -1;
    const ace::PremakeStep step = ace::premake_step(premake, answer, next, sd.bake, settling, have, me.premade, sized,
                                                    simqvfr::focus_ngx::alive(me.feature), sd.memoryShort);
    const bool coreFinal = step.noRest;
    if (step.ahead) {
        const ace::FeatureKey& ahead = step.key;
        if (!sd.old.count(ahead, simqvfr::focus_ngx::alive)) {
            ComPtr<ID3D12Device> d;
            uint64_t readyAt = 0;
            StrictMade how = StrictMade::kNoQueue;
            simqvfr::focus_ngx::Feature* made =
                SUCCEEDED(l->GetDevice(IID_PPV_ARGS(&d)))
                    ? strict_make(d.Get(), next[0], next[1], next[2], next[3], readyAt, how)
                    : nullptr;
            if (made) {
                strict_retire(made, in->eye, ahead, readyAt);  // (a spare: the switch takes it, no creation then)
                ++sd.made;
                me.premade = ahead;
                simqvfr::logf(
                    "ace multiview: focus dlss: eye %d: our feature %ux%u -> %ux%u made ahead for the size the core "
                    "draws next, on the shelf (%ux%u still drawn; %llu made)",
                    in->eye, next[0], next[1], next[2], next[3], in->width, in->height,
                    static_cast<unsigned long long>(sd.made));
            } else if (how == StrictMade::kNgxRefused || how == StrictMade::kNotAMode ||
                       how == StrictMade::kBudgetSession) {
                me.premade = ahead;  // (not tried again for it: its first call makes or refuses it, as before)
            }
        }
    }
    if (!sized || (!simqvfr::focus_ngx::alive(me.feature) && !simqvfr::focus_ngx::alive(me.pending))) {
        // A feature of this key still on the shelf (a mode made before): taken again, no creation; one whose creation
        // list hadn't completed waits for it as `pending`.
        uint64_t keptReady = 0;
        if (simqvfr::focus_ngx::Feature* kept = sd.old.take(want, simqvfr::focus_ngx::alive, keptReady)) {
            const bool ready = completed(keptReady);
            if (me.pending != kept) strict_retire(me.pending, in->eye, me.waiting, me.readyAt);
            me.pending = nullptr;
            if (ready) {
                if (me.feature != kept) strict_retire(me.feature, in->eye, me.live);
                me.feature = kept;
                me.live = want;
            } else {
                if (!sized) {  // (the old key's feature can't serve this one)
                    strict_retire(me.feature, in->eye, me.live);
                    me.feature = nullptr;
                }
                me.pending = kept;
                me.readyAt = keptReady;
            }
            me.waiting = want;
            me.w = in->width, me.h = in->height, me.ow = ow, me.oh = oh;
            me.reset = true;
            ++sd.reused;
            sd.makeWaitShare.store(0.0f);
            simqvfr::logf(
                "ace multiview: focus dlss: eye %d: our feature %ux%u -> %ux%u (preset %d) taken again off the shelf, "
                "no NGX creation%s (%llu made, %llu taken again, %llu released, %zu spares)",
                in->eye, in->width, in->height, ow, oh, want.preset,
                ready ? "" : "; its creation list still running: used once it completes",
                static_cast<unsigned long long>(sd.made), static_cast<unsigned long long>(sd.reused),
                static_cast<unsigned long long>(sd.released), sd.old.spares());
        } else {
            // With video memory short the old features go before a new one is made (not both alive at the peak):
            // retired at once, so their release runs alongside the size's rest and the core's focus-texture change.
            // At DLAA a new output size first rests (the core may still change its drawn size).
            if (sd.memoryShort && !sized) {  // (the old key's features can't serve this one: retired now, no spare)
                strict_retire(me.feature, in->eye, me.live);
                strict_retire(me.pending, in->eye, me.waiting, me.readyAt);
                me.feature = me.pending = nullptr;
            }
            if (!coreFinal && !ace::key_rested(me.rest, want, have, GetTickCount64()))
                return strict_waits(in->eye, SQVFR_FOCUS_WAIT_SIZE_RESTS),
                       strict_decline("a new focus size at DLAA: our feature made once it rests (600 ms)", in->eye), 0;
            if (const size_t retiring = sd.old.retiring(simqvfr::focus_ngx::alive);
                ace::make_waits_for_release(sd.memoryShort, retiring)) {
                static uint64_t saidAt = 0;
                if (const uint64_t ms = GetTickCount64(); ms >= saidAt + 1000) {
                    saidAt = ms;
                    simqvfr::logf(
                        "ace multiview: focus dlss: eye %d: our feature %ux%u -> %ux%u waits: video memory short, %zu "
                        "replaced feature(s) released first (their lists' window), the last image held meanwhile",
                        in->eye, in->width, in->height, ow, oh, retiring);
                }
                return strict_waits(in->eye, SQVFR_FOCUS_WAIT_OLD_RELEASED),
                       strict_decline("video memory short: the replaced features released first", in->eye), 0;
            }
            if (now < me.retryAfter && me.retryLife == life)
                return strict_decline("our feature was refused: tried again later (or after an NGX shutdown)", in->eye),
                       0;
            ComPtr<ID3D12Device> d;
            if (FAILED(l->GetDevice(IID_PPV_ARGS(&d)))) return 0;
            uint64_t readyAt = 0;
            StrictMade how = StrictMade::kNoQueue;
            simqvfr::focus_ngx::Feature* made = strict_make(d.Get(), in->width, in->height, ow, oh, readyAt, how);
            if (!made) {
                if (how == StrictMade::kOurList || how == StrictMade::kNgxRefused) {
                    me.retryAfter = now + kRetryEvaluations;
                    me.retryLife = life;
                }
                // (only NGX's own refusal marks a mode refused, and only the mode whose size it was: the frames' now)
                if (how == StrictMade::kNgxRefused && (ow != in->width || oh != in->height)) {
                    std::lock_guard<std::mutex> modeHold(mv.modeLock);
                    const float share = ace::refused_share(in->width, in->height, ow, oh, mv.mode.sent);
                    if (share > 0) sd.refusedShare.store(share);
                    simqvfr::logf(
                        "ace multiview: focus dlss: eye %d: NGX refused our feature %ux%u -> %ux%u: %s (the mode sent "
                        "%.0f%%)",
                        in->eye, in->width, in->height, ow, oh,
                        share > 0 ? "that mode marked refused, the focus views back to DLAA at the full size until "
                                    "another mode is asked"
                                  : "a size of a mode asked before (its set still in use): no mode marked refused",
                        mv.mode.sent * 100.0);
                }
                // (the minute's limit holds the mode sent at its creation: the menu says it waits, not that it runs)
                if (how == StrictMade::kBudget && (ow != in->width || oh != in->height)) {
                    std::lock_guard<std::mutex> modeHold(mv.modeLock);
                    const float share = ace::refused_share(in->width, in->height, ow, oh, mv.mode.sent);
                    if (share > 0 && sd.makeWaitShare.exchange(share) != share)
                        simqvfr::logf(
                            "ace multiview: focus dlss: eye %d: our feature %ux%u -> %ux%u for the mode %.0f%% waits "
                            "for the one NGX budget's minute (the menu says it waits)",
                            in->eye, in->width, in->height, ow, oh, share * 100.0);
                }
                // (the mode sent can't be made again this session: DLAA from the next frame, the menu says why)
                if (how == StrictMade::kBudgetSession && (ow != in->width || oh != in->height)) {
                    std::lock_guard<std::mutex> modeHold(mv.modeLock);
                    const float share = ace::refused_share(in->width, in->height, ow, oh, mv.mode.sent);
                    if (share > 0 && sd.sessionHeldShare.exchange(share) != share) {
                        sd.waitShare.store(share);
                        sd.waitWhy.store(2);
                        simqvfr::logf(
                            "ace multiview: focus dlss: eye %d: our feature %ux%u -> %ux%u can't be made this session "
                            "(the one NGX budget's session limit): the mode %.0f%% waits, the focus views drawn at "
                            "DLAA until another mode is asked or the next launch",
                            in->eye, in->width, in->height, ow, oh, share * 100.0);
                    }
                }
                if (how == StrictMade::kBusy) strict_waits(in->eye, SQVFR_FOCUS_WAIT_MAKING);
                if (how == StrictMade::kBudget) strict_waits(in->eye, SQVFR_FOCUS_WAIT_BUDGET);  // (not the session's)
                return strict_decline(how == StrictMade::kBusy       ? "our creation list is still running"
                                      : how == StrictMade::kNoQueue  ? "no queue of ACE's for our creation list yet"
                                      : how == StrictMade::kOurList  ? "our creation list not made, reset or closed"
                                      : how == StrictMade::kNotAMode ? "sizes no DLSS mode takes (too small)"
                                      : how == StrictMade::kBudget || how == StrictMade::kBudgetSession
                                          ? "the one NGX budget has no room now (focus dlss: budget: line): waits"
                                          : "NGX refused our feature (the focus dlss line above says why)",
                                      in->eye),
                       0;
            }
            strict_retire(me.pending, in->eye, me.waiting, me.readyAt);
            if (!sized) {  // (the old size's feature can't serve this one)
                strict_retire(me.feature, in->eye, me.live);
                me.feature = nullptr;
            }
            me.pending = made;
            me.waiting = want;  // (what make() baked in: the preset and flags now, rested or not)
            bake_now(me.waiting.preset, me.waiting.flags, me.waiting.gamePresets);
            me.readyAt = readyAt;
            me.w = in->width;
            me.h = in->height;
            me.ow = ow;
            me.oh = oh;
            ++sd.made;
            sd.makeWaitShare.store(0.0f);
            const simqvfr::focus_ngx::BudgetState b = simqvfr::focus_ngx::budget_state();
            simqvfr::logf(
                "ace multiview: focus dlss: eye %d: our feature %ux%u -> %ux%u made (%s, preset %d, flags 0x%x, about "
                "%.1f MB) on our list on ACE's queue (%llu made, %llu taken again, %llu released, %zu spares; the one "
                "budget: %u this minute of %u, %u this session of %u)",
                in->eye, in->width, in->height, ow, oh, ow == in->width && oh == in->height ? "DLAA" : "upscaling",
                me.waiting.preset, static_cast<unsigned>(me.waiting.flags),
                simqvfr::focus_ngx::feature_bytes(made) / (1024.0 * 1024.0), static_cast<unsigned long long>(sd.made),
                static_cast<unsigned long long>(sd.reused), static_cast<unsigned long long>(sd.released),
                sd.old.spares(), b.thisMinute, b.rules.perMinute, b.made, b.rules.perSession);
        }
    }
    if (!simqvfr::focus_ngx::alive(me.feature))
        return strict_waits(in->eye, SQVFR_FOCUS_WAIT_MAKING),
               strict_decline("our feature's creation hasn't completed yet", in->eye), 0;
    const char* why = "";
    ID3D12Resource* exposure = nullptr;
    if (e.exposure) {
        // (the core's copy of ACE's exposure, made in its deferred list from the state the queue's book holds; none:
        // its state wasn't exact there, and a guessed exposure would not match ACE's)
        const bool has = in->size >= offsetof(SqvfrFocusUpscale, exposureWanted) + sizeof(int32_t);
        if (!has || !in->exposure)
            return strict_decline(has ? "the core couldn't copy ACE's exposure exactly (its exposure line says why)"
                                      : "the core doesn't copy ACE's exposure (an older core)",
                                  in->eye),
                   0;
        exposure = static_cast<ID3D12Resource*>(in->exposure);
    }
    (void)why;
    {  // The core's jitter (measured from ACE's projections) against what ACE told NGX for this frame: ACE draws
        // drawnX of its x jitter (its single-pass stereo), all of y. A disagreement is logged, never corrected here.
        // (the core's own shift taken out first: told = density x the eye's + shift)
        const bool shifted = core_shifted(in);
        const float ours[2] = {
            in->density[0] > 0 ? (in->jitter[0] - (shifted ? in->shift[0] : 0.0f)) / in->density[0] : 0.0f,
            in->density[1] > 0 ? (in->jitter[1] - (shifted ? in->shift[1] : 0.0f)) / in->density[1] : 0.0f};
        const float aces[2] = {e.jitter[0] * sd.drawnX, e.jitter[1]};
        static std::atomic<int> disagreeLogged{0};
        if ((std::fabs(ours[0] - aces[0]) > 0.02f || std::fabs(ours[1] - aces[1]) > 0.02f) &&
            disagreeLogged.fetch_add(1) < 12)
            simqvfr::logf(
                "ace multiview: focus dlss: eye %d jitter disagrees: the core's %.4f,%.4f eye px against "
                "ACE's NGX %.4f,%.4f (x %.0f%% drawn): %.4f,%.4f",
                in->eye, ours[0], ours[1], e.jitter[0], e.jitter[1], sd.drawnX * 100, aces[0], aces[1]);
    }
    simqvfr::focus_ngx::Inputs inputs;
    inputs.color = static_cast<ID3D12Resource*>(in->colour);
    inputs.depth = static_cast<ID3D12Resource*>(in->depth);
    inputs.motion = static_cast<ID3D12Resource*>(in->motion);
    inputs.output = static_cast<ID3D12Resource*>(in->output);
    inputs.exposure = exposure;  // (ours, ACE's copied; null as ACE's when it gives none)
    inputs.width = in->width;
    inputs.height = in->height;
    inputs.jitter[0] = in->jitter[0];  // the core's, measured from ACE's projections (focus pixels)
    inputs.jitter[1] = in->jitter[1];
    inputs.motionScale[0] = inputs.motionScale[1] = 1.0f;  // (the core's vectors are focus pixels)
    inputs.game = &e;  // pre-exposure, exposure scale, sharpness, frame time: this frame's evaluation's
    inputs.reset = me.reset || in->reset != 0 || e.reset != 0;
    if (sd.probe) optimal_probe(me.feature, ow, oh);  // (ace_focus_dlss_probe=1: once per output size, two at most)
    if (!simqvfr::focus_ngx::evaluate(l, me.feature, inputs))
        return strict_decline("our evaluation refused (the focus dlss line above says why)", in->eye), 0;
    me.reset = false;
    if (!me.said) {
        me.said = true;
        simqvfr::logf(
            "ace multiview: focus dlss: eye %d's focus view by our DLAA feature %ux%u in the core's focus aa (exact "
            "states, the core's scope and lock, our feature's creation completed); jitter told %.3f,%.3f (the core's, "
            "from ACE's projections; ACE told NGX %.3f,%.3f, x density %.3f,%.3f); ACE's exposure %s copied, "
            "pre-exposure %s%.3g",
            in->eye, in->width, in->height, in->jitter[0], in->jitter[1], e.jitter[0], e.jitter[1],
            e.jitter[0] * in->density[0], e.jitter[1] * in->density[1], e.exposure ? e.exposureName.c_str() : "none",
            e.hasPreExposure ? "" : "(unset) ", e.preExposure);
    }
    return 1;
}

// Focus quality: the share asked ([dlss] focus_scale, set_size's render scale), held until it rests.
void focus_mode_ask(double share) {
    std::lock_guard<std::mutex> hold(mv.modeLock);
    const float was = mv.mode.pending;
    ace::focus_mode_ask(mv.mode, share, GetTickCount64());
    if (mv.mode.pending != was) {  // (another mode asked: NGX and the budget tried again)
        sd.refusedShare.store(0.0f);
        if (sd.sessionHeldShare.exchange(0.0f) > 0) sd.waitShare.store(0.0f), sd.waitWhy.store(0);
    }
}
// Whether the mode `share` can be sent now: the DLSS features it needs that neither eye has in use, pending or on the
// shelf are kept for it in the one NGX budget at once (`need` of them, a mode may take the minute's last two; `why`
// the limit that holds it: 1 the minute's, 2 the session's; 0 with false: not decided this frame). sd.lock only
// tried: the frame thread never waits for a creation under it.
// (Lock order: sd.lock, then the budget's; mv.modeLock is never held here.)
bool mode_affordable(float share, int& why, unsigned& need) {
    std::unique_lock<std::mutex> hold(sd.lock, std::try_to_lock);
    if (!hold.owns_lock()) return why = 0, false;
    const ace::FeatureKey have[2] = {sd.eyes[0].pending ? sd.eyes[0].waiting : sd.eyes[0].live,
                                     sd.eyes[1].pending ? sd.eyes[1].waiting : sd.eyes[1].live};
    ace::FeatureKey want[2];
    need = ace::mode_cost(
        share, have, [](const ace::FeatureKey& k) { return sd.old.count(k, simqvfr::focus_ngx::alive); }, want);
    simqvfr::focus_ngx::BudgetWait w = simqvfr::focus_ngx::BudgetWait::kNone;
    if (simqvfr::focus_ngx::creation_reserve(simqvfr::focus_ngx::BudgetUse::kMode, need, "a focus mode", &w,
                                             share >= 1.0f))
        return true;
    why = w == simqvfr::focus_ngx::BudgetWait::kMinute ? 1 : 2;
    return false;
}
// Each frame: the share the frames carry (the asked one once rested and its features fit the one NGX budget, else the
// one before still drawn; DLAA while NGX refused that one's feature).
float focus_mode_now() {
    const uint64_t nowMs = GetTickCount64();
    float pending = 1.0f, sent = 1.0f;
    uint64_t since = 0;
    {
        std::lock_guard<std::mutex> hold(mv.modeLock);
        pending = mv.mode.pending, sent = mv.mode.sent, since = mv.mode.since;
    }
    const bool fsrUp = fsrUpscales.load(std::memory_order_relaxed);
    // (a size that moves the output asked too: focus_size_now decides both together, one pair for both)
    if (sd.on && mv.sentSeen && pending != sent && ace::size_moves_output(mv.sent, mv.size))
        return fsrUp ? sent : ace::frames_share(sent, sd.refusedShare.load(), sd.sessionHeldShare.load());
    int why = 0;
    unsigned need = 0;
    const bool due = pending != sent && nowMs >= since + ace::kFocusModeSettleMs;
    const bool afford = !due || !ace::ngx_budget_needed(sd.on, fsrUp) || mode_affordable(pending, why, need);
    std::lock_guard<std::mutex> hold(mv.modeLock);
    if (afford) {
        if (ace::focus_mode_step(mv.mode, nowMs))
            simqvfr::logf(
                "ace multiview: focus quality: the focus views' render scale %.0f%% sent (%s, rested %llu ms%s)",
                mv.mode.sent * 100.0,
                mv.mode.sent < 1.0f
                    ? (fsrUp ? "upscaled by FSR to the size asked (ACE's FSR handed over: no NGX budget)"
                             : "upscaled by our DLSS to the size asked")
                : fsrUp ? "Native AA by FSR"
                        : "DLAA",
                static_cast<unsigned long long>(ace::kFocusModeSettleMs),
                sd.waitShare.load() > 0 ? "; it waited for the one NGX budget" : "");
        if ((!due || mv.mode.sent == pending) && sd.sessionHeldShare.load() <= 0)  // (a session's hold says so)
            sd.waitShare.store(0.0f), sd.waitWhy.store(0);
    } else if (why && (sd.waitShare.load() != pending || sd.waitWhy.load() != why)) {
        sd.waitShare.store(pending);
        sd.waitWhy.store(why);
        simqvfr::logf(
            "ace multiview: focus quality: the focus views' mode %.0f%% waits: its %u DLSS feature(s) don't fit the "
            "one "
            "NGX budget now (%s); %.0f%% still drawn, the mode asked kept and sent once there is room",
            pending * 100.0, need, why == 1 ? "made often this minute" : "made many times this session",
            mv.mode.sent * 100.0);
    }
    // (NGX's refusals and session limit are our DLSS's: under ACE's FSR handed over they hold no mode)
    return fsrUp ? mv.mode.sent : ace::frames_share(mv.mode.sent, sd.refusedShare.load(), sd.sessionHeldShare.load());
}

// Each frame: the live focus size the frames carry. One that changes the focus views' output needs both eyes' features
// made again: sent once it stood kSizeRestMs (a player still stepping makes none) and both eyes' creations are kept
// for it in the one NGX budget (never the minute's last two: a mode's), else the size before still drawn (never no
// image), the menu told, and the one asked sent once there is room. Nothing waits at start or for a box change that
// keeps the output.
void focus_size_now() {
    const ace::LiveFocusSize asked = mv.size;
    if (!mv.sentSeen || !ace::size_moves_output(mv.sent, asked) || !sd.on) {
        if (!mv.sentSeen || ace::size_moves_output(mv.sent, asked)) mv.sizeSentMs = GetTickCount64();
        mv.sent = asked, mv.sentSeen = true;
        sd.sizeWaitWhy.store(0);
        sd.jointWait.store(false);
        mv.sizeRest = {};
        return;
    }
    const uint64_t nowMs = GetTickCount64();
    const uint64_t restMs = ace::size_rest_ms(mv.sent, asked);  // (a shrink shown by the crop rests longer)
    const bool sizeRested = ace::size_rested(mv.sizeRest, asked, nowMs, restMs);
    if (!ace::ngx_budget_needed(true, fsrUpscales.load(std::memory_order_relaxed))) {
        // (ACE's FSR handed over: the core's FSR contexts made again for it, no NGX feature: the rest alone)
        if (!sizeRested) return;
        mv.sent = asked;
        mv.sizeRest = {};
        mv.sizeSentMs = nowMs;
        sd.sizeWaitWhy.store(0);
        sd.jointWait.store(false);
        simqvfr::logf(
            "ace multiview: live focus size: %.1f%% x %.1f%% of the eye sent after it stood %llu ms (FSR upscales the "
            "focus views: no NGX budget)",
            asked.box * asked.scale * 100, ace::box_y_of(asked) * ace::scale_y_of(asked) * 100,
            static_cast<unsigned long long>(restMs));
        return;
    }
    float sent = 1.0f, pending = 1.0f;
    uint64_t since = 0;
    {
        std::lock_guard<std::mutex> hold(mv.modeLock);
        sent = mv.mode.sent, pending = mv.mode.pending, since = mv.mode.since;
    }
    const ace::JointDecision d =
        ace::joint_decision(true, sizeRested, pending != sent, nowMs >= since + ace::kFocusModeSettleMs);
    if (d == ace::JointDecision::kWait) return;  // (the size before drawn, its features too)
    simqvfr::focus_ngx::BudgetWait w = simqvfr::focus_ngx::BudgetWait::kNone;
    if (d == ace::JointDecision::kBoth) {  // (one pair: the new size drawn at the new mode)
        if (simqvfr::focus_ngx::creation_reserve(simqvfr::focus_ngx::BudgetUse::kMode, ace::kSizeCost,
                                                 "a focus size and mode together", &w, pending >= 1.0f)) {
            simqvfr::focus_ngx::creation_give_back(simqvfr::focus_ngx::BudgetUse::kSize, "the size goes with the mode");
            mv.sent = asked;
            mv.sizeRest = {};
            mv.sizeSentMs = nowMs;
            {
                std::lock_guard<std::mutex> hold(mv.modeLock);
                ace::focus_mode_step(mv.mode, nowMs);
            }
            const bool waited = sd.sizeWaitWhy.exchange(0) != 0 || sd.waitShare.load() > 0;
            sd.jointWait.store(false);
            if (sd.sessionHeldShare.load() <= 0) sd.waitShare.store(0.0f), sd.waitWhy.store(0);
            simqvfr::logf(
                "ace multiview: live focus size: %.1f%% x %.1f%% of the eye and the mode %.0f%% sent together (one "
                "pair of DLSS features for both, kept in the one NGX budget%s)",
                asked.box * asked.scale * 100, ace::box_y_of(asked) * ace::scale_y_of(asked) * 100, pending * 100.0,
                waited ? "; they waited for it" : "");
            return;
        }
        const int why = w == simqvfr::focus_ngx::BudgetWait::kMinute ? 1 : 2;
        const bool said = sd.sizeWaitWhy.exchange(why) == why && sd.waitShare.load() == pending;
        sd.waitShare.store(pending), sd.waitWhy.store(why);
        sd.jointWait.store(true);
        if (!said)
            simqvfr::logf(
                "ace multiview: live focus size: %.1f%% x %.1f%% of the eye and the mode %.0f%% wait together: their "
                "one pair of DLSS features doesn't fit the one NGX budget now (%s); the size and mode before still "
                "drawn, both sent at once when one pair fits",
                asked.box * asked.scale * 100, ace::box_y_of(asked) * ace::scale_y_of(asked) * 100, pending * 100.0,
                why == 1 ? "made often this minute" : "made many times this session");
        return;
    }
    if (simqvfr::focus_ngx::creation_reserve(simqvfr::focus_ngx::BudgetUse::kSize, ace::kSizeCost, "a focus size", &w,
                                             sent >= 1.0f)) {
        if (sd.sizeWaitWhy.exchange(0))
            simqvfr::log_line("ace multiview: live focus size: the size that waited for the one NGX budget sent");
        simqvfr::logf(
            "ace multiview: live focus size: %.1f%% x %.1f%% of the eye sent after it stood %llu ms (both eyes' "
            "creations kept for it)",
            asked.box * asked.scale * 100, ace::box_y_of(asked) * ace::scale_y_of(asked) * 100,
            static_cast<unsigned long long>(restMs));
        mv.sent = asked;
        mv.sizeRest = {};
        mv.sizeSentMs = nowMs;
        sd.jointWait.store(false);
        return;
    }
    sd.jointWait.store(false);
    const int why = w == simqvfr::focus_ngx::BudgetWait::kMinute ? 1 : 2;
    if (sd.sizeWaitWhy.exchange(why) != why)
        simqvfr::logf(
            "ace multiview: live focus size: %.1f%% x %.1f%% of the eye waits: both eyes' DLSS features don't fit the "
            "one NGX budget now (%s); the size before (%.1f%% x %.1f%%) still drawn, the one asked sent once there is "
            "room",
            asked.box * asked.scale * 100, ace::box_y_of(asked) * ace::scale_y_of(asked) * 100,
            why == 1 ? "made often this minute" : "made many times this session, DLAA has room",
            mv.sent.box * mv.sent.scale * 100, ace::box_y_of(mv.sent) * ace::scale_y_of(mv.sent) * 100);
}

// Each frame (mode 1): our jitter for the frames recorded from now on and ACE's predicted one, as a focus shift.
void dlss_frame_shift(float (&shift)[2][2]) {
    std::memset(shift, 0, sizeof(shift));
    if (!fd.on || fd.jitterMode != 1) return;
    float own[2], predicted[2];
    bool known;
    {
        std::lock_guard<std::mutex> lock(fd.jitterLock);
        simqvfr::mv12::own_jitter(++fd.frame, fd.own);
        fd.predictedKnown = fd.history.predict(fd.predicted);
        if (!fd.predictedKnown) fd.predicted[0] = fd.predicted[1] = 0;
        std::memcpy(own, fd.own, sizeof(own));
        std::memcpy(predicted, fd.predicted, sizeof(predicted));
        known = fd.predictedKnown;
    }
    const float density[2] = {static_cast<float>(mv.sent.scale),
                              static_cast<float>(ace::scale_y_of(mv.sent))};  // (focus px per eye px)
    float one[2];
    simqvfr::mv12::focus_shift(own, predicted, fd.drawnX, density, fd.sign, one);
    shift[0][0] = shift[1][0] = one[0];
    shift[0][1] = shift[1][1] = one[1];
    static bool said = false;
    if (!said && known) {
        said = true;
        simqvfr::log_line(
            "ace multiview: dlss: ACE's jitter sequence found periodic: its next jitter predicted, our "
            "own swapped in for the focus views");
    }
}

// Live eyes: the region ACE's work on a list is drawn with, for its DLSS evaluation on that list (focus_ngx's detour).
bool live_region_of(ID3D12GraphicsCommandList* list, simqvfr::live_dlss::Region& out) {
    uint32_t v[4] = {};
    if (!mv.table || !mv.liveRegion || mv.table->list_eye_region(list, v) != 1) return false;
    out = {v[0], v[1], v[2], v[3]};
    return true;
}
// no_dlss_check's readings (below), for live_inputs_now's anti-aliasing word too.
std::atomic<uint8_t> noDlssNow{static_cast<uint8_t>(ace::NoDlss::kNotDrawing)};
std::atomic<bool> gameFsrCalls{false};
// Live eyes: ACE's constants the region changes (live_constants.h), handed to the core at the start and again when
// [experiment] ace_live_exposure_fix changes (live_exposure.h). A core that refuses the fix's rules (one before
// the finer mip) gets the rules without them.
void give_live_constants(const SqvfrD3D12MultiView* t, bool exposureFix) {
    if (!reaches(t, &SqvfrD3D12MultiView::set_live_constants) || !t->set_live_constants) {
        simqvfr::log_line(
            "ace multiview: live eyes: the core has no set_live_constants: ACE's constants stay at the launch "
            "size (the periphery is held)");
        return;
    }
    for (int pass = 0; pass < 2; ++pass) {
        const bool fix = exposureFix && pass == 0;
        const std::vector<ace::LiveConstRule> table = ace::live_rules(fix);
        std::vector<SqvfrLiveConstantRule> rules(table.size());
        for (size_t i = 0; i < table.size(); ++i) {
            const ace::LiveConstRule& r = table[i];
            rules[i] = {sizeof(SqvfrLiveConstantRule),
                        r.stage,
                        r.shader,
                        0,
                        r.reg,
                        r.rows,
                        r.row,
                        r.components,
                        r.op,
                        r.type,
                        r.srcRow,
                        r.srcComp,
                        r.coef};
        }
        const int32_t taken = t->set_live_constants(rules.data(), static_cast<uint32_t>(rules.size()));
        simqvfr::logf("ace multiview: live eyes: %d of %zu constant rule(s) taken by the core%s", taken, rules.size(),
                      fix ? " (with the exposure fix: the histogram at a finer mip, ace_live_exposure_fix=1)" : "");
        if (!fix || taken == static_cast<int32_t>(rules.size())) return;
        simqvfr::log_line(
            "ace multiview: live eyes: the core refused the exposure fix's rules (a core before the finer mip): "
            "the rules again without it");
    }
}
// [experiment] ace_live_exposure_log: the core's dispatch probes on ACE's histogram and histogramAverage, a line a
// second (live_exposure.h); off: none.
void exposure_shots(void*, const SqvfrDispatchProbeShot* shots, uint32_t count) {
    simqvfr::log_line(ace::exposure_line(shots, count).c_str());
}
void give_exposure_probes(const SqvfrD3D12MultiView* t, bool on) {
    if (!reaches(t, &SqvfrD3D12MultiView::set_dispatch_probes) || !t->set_dispatch_probes) {
        if (on)
            simqvfr::log_line(
                "ace multiview: live exposure log: the core has no dispatch probes (set_dispatch_probes): no line");
        return;
    }
    const std::vector<SqvfrDispatchProbe> probes = ace::exposure_probes();
    const int32_t taken =
        on ? t->set_dispatch_probes(probes.data(), static_cast<uint32_t>(probes.size()), &exposure_shots, nullptr)
           : t->set_dispatch_probes(nullptr, 0, nullptr, nullptr);
    simqvfr::logf("ace multiview: live exposure log %s (ace_live_exposure_log=%d, read live): %d probe(s) taken",
                  on ? "on: a line a second, \"ace live exposure:\"" : "off", on ? 1 : 0, taken);
}
// Why the launch size holds now, from what ACE really does (live_eyes.h), read a few times a second. Called from
// frame_end, set_eye_scale and the menu's dlss_state on their own threads: one at a time.
// `raw`: the same reading before live_msaa's override (what ACE really runs: the menu's and notices' words).
ace::LiveEyesInputs live_inputs_now(ace::LiveEyesInputs* raw = nullptr) {
    static std::mutex inputsLock;
    std::lock_guard<std::mutex> hold(inputsLock);
    static ace::LiveSeen evals, msaa;
    static ace::LiveEyesInputs last, lastRaw;
    static ULONGLONG at = 0;
    const ULONGLONG now = GetTickCount64();
    if (at && now - at < 250) {
        if (raw) *raw = lastRaw;
        return last;
    }
    at = now;
    ace::LiveEyesInputs in;
    // (frame generation that takes a live eye size with each frame, the paced D3D12 engine's, holds nothing; a core
    // without the entry: held, as before)
    in.framegen = mv.framegen && !(mv.table && reaches(mv.table, &SqvfrD3D12MultiView::framegen_live_eyes) &&
                                   mv.table->framegen_live_eyes() == 1);
    in.regionKnown = mv.liveRegion;
    const simqvfr::focus_ngx::CreateInfo ci = simqvfr::focus_ngx::create_info();
    in.dlssSeen = ace::live_running(evals, simqvfr::focus_ngx::game_evaluations(), now);
    in.msaa = mv.table && reaches(mv.table, &SqvfrD3D12MultiView::count) &&
              ace::live_running(msaa, mv.table->count(SQVFR_MV12_GAME_MSAA_RESOLVES), now);
    ace::aa_newest(in.msaa, msaa.atMs, in.dlssSeen, evals.atMs);  // (a switch read at once, not after 2 s)
    in.dlssBelow = in.dlssSeen && dlss_below_output(ci.seen, ci.width, ci.height, ci.outWidth, ci.outHeight, true);
    // (the game's AA as game_aa_of maps it: an MSAA session never held by the weak FSR module check)
    const int32_t gameAa =
        ace::game_aa_of(in.msaa, in.dlssSeen, static_cast<ace::NoDlss>(noDlssNow.load(std::memory_order_relaxed)),
                        gameFsrCalls.load(std::memory_order_relaxed),
                        static_cast<ace::FsrFocus>(fsrFocusNow.load(std::memory_order_relaxed)));
    in.fsr = ace::live_fsr_of(gameAa, GetModuleHandleW(L"amd_fidelityfx_upscaler_dx12.dll") != nullptr);
    const simqvfr::focus_ngx::LiveDlssStats st = simqvfr::focus_ngx::live_dlss_stats();
    in.mvUnknown = st.mvUnknown != 0;  // (for the session: the detour said which scale once)
    lastRaw = in;
    if (raw) *raw = in;
    {  // (the mod's off switch, read live: once a second)
        static ULONGLONG readAt = 0;
        if (!mv.ini.empty() && now - readAt >= 1000) {
            readAt = now;
            const bool fsrOn =
                ace::live_fsr_trial_on(read_uint(mv.ini.c_str(), L"ace_live_fsr_trial", ace::kLiveFsrTrialDefault));
            if (fsrOn != fsr_live_key()) {
                {
                    std::lock_guard<std::mutex> book(fl.lock);
                    fl.book.set_key(fsrOn);
                }
                simqvfr::logf("ace multiview: live eyes: under ACE's FSR %s (ace_live_fsr_trial=%d, read live)",
                              fsrOn
                                  ? "the trial on: ACE's FSR told the region on a copy, its passes in the core's scope"
                                  : "the trial off: its FSR hold stands; the scope and copies end once the eyes are "
                                    "back at the launch size",
                              fsrOn ? 1 : 0);
            }
            const bool fix = read_uint(mv.ini.c_str(), L"ace_live_exposure_fix", 1) != 0;
            if (fix != mv.exposureFix && mv.table) {
                mv.exposureFix = fix;
                simqvfr::logf(
                    "ace multiview: live eyes: exposure fix %s (ace_live_exposure_fix=%d, read live)",
                    fix ? "on: ACE's histogram meters a finer mip of the live region (the core's finer mip line says k)"
                        : "off: ACE's histogram at the game's mip of the live region, as before",
                    fix ? 1 : 0);
                give_live_constants(mv.table, fix);
            }
            const bool expLog = read_uint(mv.ini.c_str(), L"ace_live_exposure_log", 0) != 0;
            if (expLog != mv.exposureLog && mv.table) {
                mv.exposureLog = expLog;
                give_exposure_probes(mv.table, expLog);
            }
            const bool on = read_uint(mv.ini.c_str(), L"ace_live_msaa_trial", 1) != 0;
            if (on != mv.liveMsaaTrial) {
                mv.liveMsaaTrial = on;
                simqvfr::logf("ace multiview: live eyes: under ACE's MSAA %s (ace_live_msaa_trial=%d, read live)",
                              on ? "on: its MSAA and no-DLSS-seen holds lifted while its MSAA runs"
                                 : "off: its MSAA hold stands, the launch size held while ACE's MSAA resolves run",
                              on ? 1 : 0);
            }
        }
    }
    const char* kept = ace::live_msaa_kept(in, mv.liveMsaaTrial);
    static const char* keptSaid = "";
    if (in.msaa && kept != keptSaid) {
        keptSaid = kept;
        if (kept)
            simqvfr::logf("ace multiview: live eyes: ACE's MSAA: its MSAA hold stands: %s", kept);
        else
            simqvfr::log_line(
                "ace multiview: live eyes: ACE's MSAA: its MSAA and no-DLSS-seen holds lifted (ACE's per-eye resolves "
                "resized by the live rules; the core's own hold, if any, says its reason)");
    }
    in = ace::live_msaa(in, mv.liveMsaaTrial);
    {  // (live periphery under ACE's FSR: lifted only at Native AA with the hook's editor and the core's scope)
        const ace::LiveFsrFacts facts = live_fsr_facts(gameAa, now);
        const char* fsrKept = ace::live_fsr_kept(in, facts);
        static const char* fsrSaid = "";
        if (in.fsr && fsrKept != fsrSaid) {
            fsrSaid = fsrKept;
            if (fsrKept)
                simqvfr::logf("ace multiview: live eyes: ACE's FSR: its FSR hold stands: %s", fsrKept);
            else
                simqvfr::log_line(
                    "ace multiview: live eyes: ACE's FSR: its FSR and no-DLSS-seen holds lifted (Native AA: its "
                    "per-eye halves an identity, told the region on a copy, its passes in the core's scope)");
        }
        in = ace::live_fsr(in, facts);
    }
    last = in;
    return in;
}
// The mod's live keys read once a second at the frame's end (as live_inputs_now's), never in a list's recording.
void live_keys_second() {
    static ULONGLONG readAt = 0;
    const ULONGLONG now = GetTickCount64();
    if (!sd.on || mv.ini.empty() || now - readAt < 1000) return;
    readAt = now;
    const bool on = read_uint(mv.ini.c_str(), L"ace_focus_dlss_premake", 1) != 0;
    if (sd.premake.exchange(on, std::memory_order_relaxed) != on)
        simqvfr::logf("ace multiview: focus dlss: premake %s (ace_focus_dlss_premake=%d, read live)", on ? "on" : "off",
                      on ? 1 : 0);
}
// Each frame: the hold sent again when it starts or ends (a hold that ends resumes the region with no relaunch), and
// each second the share of ACE's evaluations told the region's jitter.
void live_eyes_frame() {
    if (!mv.table || !mv.liveEyes) return;
    const ace::LiveEyesInputs in = live_inputs_now();
    const char* hold = ace::live_eyes_hold(in);
    static const char* said = "";
    const double scale = mv.liveScale.load();
    if (hold != said) {
        if (scale < 0.995) {
            if (hold)
                simqvfr::logf("ace multiview: live eyes: the periphery (%.0f%%) held at the launch size: %s",
                              scale * 100, hold);
            else
                simqvfr::logf("ace multiview: live eyes: the hold ended (%s): the periphery %.0f%% live again",
                              *said ? said : "starting", scale * 100);
        }
        said = hold;
        mv.table->set_eye_region(scale, scale, hold ? 1 : 0);
    }
    static ULONGLONG secondAt = 0;
    static simqvfr::focus_ngx::LiveDlssStats last{};
    const ULONGLONG now = GetTickCount64();
    if (now - secondAt < 1000) return;
    secondAt = now;
    const simqvfr::focus_ngx::LiveDlssStats st = simqvfr::focus_ngx::live_dlss_stats();
    const uint64_t n = st.evaluations - last.evaluations, live = st.live - last.live;
    if (live || st.resets != last.resets)
        simqvfr::logf(
            "ace multiview: live eyes: dlss last second: %llu evaluation(s), %llu of a live region, %llu told the "
            "region's jitter (%.0f%% of the live ones), %llu reset(s), %llu vector scale(s) put right, %llu not "
            "understood",
            static_cast<unsigned long long>(n), static_cast<unsigned long long>(live),
            static_cast<unsigned long long>(st.corrected - last.corrected),
            live ? 100.0 * static_cast<double>(st.corrected - last.corrected) / static_cast<double>(live) : 0.0,
            static_cast<unsigned long long>(st.resets - last.resets),
            static_cast<unsigned long long>(st.mvUv - last.mvUv),
            static_cast<unsigned long long>(st.mvUnknown - last.mvUnknown));
    last = st;
    static uint64_t fsrLast[7] = {};
    uint64_t fsrNow[7];
    {
        std::lock_guard<std::mutex> book(fl.lock);
        const ace::FsrLiveBook& k = fl.book;
        const uint64_t v[7] = {k.dispatches, k.live, k.corrected, k.resets, k.mvUv, k.mvUnknown, k.unknown};
        std::memcpy(fsrNow, v, sizeof(v));
    }
    if (fsrNow[1] != fsrLast[1] || fsrNow[6] != fsrLast[6] || fsrNow[3] != fsrLast[3]) {
        uint64_t d[7];
        for (int i = 0; i < 7; ++i) d[i] = fsrNow[i] - fsrLast[i];
        simqvfr::logf(
            "ace multiview: live eyes: fsr last second: %llu dispatch(es), %llu of a live region, %llu told the "
            "region's jitter, %llu reset(s), %llu vector scale(s) put right, %llu not understood, %llu region not "
            "known",
            static_cast<unsigned long long>(d[0]), static_cast<unsigned long long>(d[1]),
            static_cast<unsigned long long>(d[2]), static_cast<unsigned long long>(d[3]),
            static_cast<unsigned long long>(d[4]), static_cast<unsigned long long>(d[5]),
            static_cast<unsigned long long>(d[6]));
    }
    std::memcpy(fsrLast, fsrNow, sizeof(fsrNow));
}

// A bounded kind of log line: true while under `cap`; at the cap one last line says the rest of that kind isn't logged
// this session (a quiet log then means the cap, not nothing happening).
bool line_budget(uint32_t& said, uint32_t cap, const char* kind) {
    if (said < cap) return ++said, true;
    if (said == cap) {
        ++said;
        simqvfr::logf("%s: %u lines said this session: further lines of this kind are not logged this session", kind,
                      cap);
    }
    return false;
}

// The multi-view path needs ACE's DLSS at DLAA (dlaa_notice.h): checked a few times a second from frame_end, the notice
// shown once ACE's DLSS has rendered below its output for the hold, again each minute while it does, and a short "back"
// one once DLAA has stood; a menu or a load (no evaluations) neither fires nor clears it.
std::string utf8_of(const wchar_t* text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
}
void dlaa_notice_check() {
    static DlaaNoticeState state;
    static ULONGLONG checkedAt = 0, evalsAt = 0;
    static uint64_t evals = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - checkedAt < 250) return;
    checkedAt = now;
    const uint64_t n = simqvfr::focus_ngx::game_evaluations();
    if (n != evals) evals = n, evalsAt = now;
    const simqvfr::focus_ngx::CreateInfo ci = simqvfr::focus_ngx::create_info();
    const bool evaluating = ci.seen && evalsAt && now - evalsAt < 2000;
    const bool below = dlss_below_output(ci.seen, ci.width, ci.height, ci.outWidth, ci.outHeight, true);
    switch (dlaa_notice_step(state, evaluating, below, now)) {
        case DlaaNoticeEvent::kFire:
            if (line_budget(state.lines, kNoticeLines, "ace multiview: dlaa notice"))
                simqvfr::logf(
                    "ace multiview: dlaa notice: ACE's DLSS renders its eyes at %ux%u below its output %ux%u (mode %d) "
                    "for %.1f s: its render-size targets get no focus views on this path, so the focus view and frame "
                    "generation stop; the headset notice asks for DLAA or the classic replay (shown %llu time(s) this "
                    "session)",
                    ci.width, ci.height, ci.outWidth, ci.outHeight, ci.quality, state.stoodMs / 1000.0,
                    static_cast<unsigned long long>(state.fired));
            [[fallthrough]];
        case DlaaNoticeEvent::kRepeat:
            simqvfr::games::game_notice(utf8_of(kNoticeDlaaTitle).c_str(),
                                        (utf8_of(kNoticeDlaaLine1) + "\n" + utf8_of(kNoticeDlaaLine2)).c_str(), 12000);
            break;
        case DlaaNoticeEvent::kClear:
            if (line_budget(state.lines, kNoticeLines, "ace multiview: dlaa notice"))
                simqvfr::logf(
                    "ace multiview: dlaa notice: cleared: ACE's DLSS at DLAA again for %.1f s (feature %ux%u, output "
                    "%ux%u)",
                    state.stoodMs / 1000.0, ci.width, ci.height, ci.outWidth, ci.outHeight);
            simqvfr::games::game_notice(utf8_of(kNoticeDlaaBackTitle).c_str(), utf8_of(kNoticeDlaaBackLine).c_str(),
                                        3000);
            break;
        default:
            break;
    }
}

// ACE's DLSS while the multi-view draws (game_aa.h), checked a few times a second from frame_end: the menu's word for
// ACE's anti-aliasing (dlss_state) and frame generation's notice (framegen_notice.h) read it. The notice when no DLSS of
// ACE's evaluated for kNoDlssHoldMs with the multi-view drawing at every check, again only after it cleared and came
// back; MSAA named only while its resolves are counted, FSR only from the FSR watch's own count of ACE's calls.
// ACE's FSR handover each check (no_dlss_check): whether its FSR is the focus views' upscaler, the menu's state, the
// core told when ACE's upscaler changed (DLSS to FSR or back), and the headset notice while it runs below Native AA.
void fsr_focus_step(ULONGLONG now) {
    static ace::LiveSeen dlssEvals, fsrDispatches;
    static ace::UpscalerWatch watch;
    static ace::FsrNoticeState notice;
    const bool dlss = ace::live_running(dlssEvals, simqvfr::focus_ngx::game_evaluations(), now);
    const bool fsr = ff.on && ace::live_running(fsrDispatches, ff.upscales.load(), now);
    const bool below = fsr && !dlss && ff.lastBelow.load(std::memory_order_relaxed);
    fsrUpscales.store(fsr && !dlss && !below, std::memory_order_relaxed);
    fsrFocusNow.store(static_cast<uint8_t>(ace::fsr_focus_state(ff.on, fsr && !dlss, below)),
                      std::memory_order_relaxed);
    if (!ff.on) return;
    if (ace::upscaler_changed(watch, ace::upscaler_now(dlss, fsr))) {
        const bool told = reaches(mv.table, &SqvfrD3D12MultiView::focus_aa_restart) && mv.table->focus_aa_restart();
        simqvfr::logf(
            "ace focus fsr: ACE's upscaler changed to its %s (change %llu this session): %s",
            watch.last == ace::GameUpscaler::kFsr ? "FSR" : "DLSS", static_cast<unsigned long long>(watch.changes),
            told ? "the core's focus AA told (both focus views' histories reset, FSR allowed again where our DLSS "
                   "declines)"
                 : "this core has no focus_aa_restart: FSR stays off where our DLSS worked, until the next launch");
    }
    switch (ace::fsr_notice_step(notice, fsr && !dlss, below, now)) {
        case ace::FsrNoticeEvent::kFire:
            if (line_budget(notice.lines, ace::kFsrNoticeLines, "ace focus fsr: notice"))
                simqvfr::logf(
                    "ace focus fsr: notice: ACE's FSR renders below its output (not Native AA) for %.0f s: its "
                    "render-size targets get no focus views on this path, so the focus view stops; the headset notice "
                    "asks for Native AA (shown %llu time(s) this session)",
                    notice.stoodMs / 1000.0, static_cast<unsigned long long>(notice.fired));
            [[fallthrough]];
        case ace::FsrNoticeEvent::kRepeat:
            simqvfr::games::game_notice(utf8_of(ace::kNoticeFsrTitle).c_str(),
                                        (utf8_of(ace::kNoticeFsrLine1) + "\n" + utf8_of(ace::kNoticeFsrLine2)).c_str(),
                                        12000);
            break;
        case ace::FsrNoticeEvent::kClear:
            if (line_budget(notice.lines, ace::kFsrNoticeLines, "ace focus fsr: notice"))
                simqvfr::logf("ace focus fsr: notice: cleared: ACE's FSR at Native AA again for %.0f s",
                              notice.stoodMs / 1000.0);
            simqvfr::games::game_notice(utf8_of(ace::kNoticeFsrBackTitle).c_str(),
                                        utf8_of(ace::kNoticeFsrBackLine).c_str(), 3000);
            break;
        default:
            break;
    }
    // Texture sets named again and again (textures that change every frame): said every 30 s at most while it rises.
    static uint64_t readsSaid = 0, saidAt = 0;
    if (now - saidAt >= 30000) {
        uint64_t reads = 0, hits = 0;
        {
            std::lock_guard<std::mutex> hold(ff.lock);
            reads = ff.book.nameReads, hits = ff.book.setHits;
        }
        if (reads > readsSaid + 8)
            simqvfr::logf(
                "ace focus fsr: ACE's FSR texture sets named %llu times so far (%llu since the last line; found again "
                "among a context's remembered sets %llu): its textures keep changing",
                static_cast<unsigned long long>(reads), static_cast<unsigned long long>(reads - readsSaid),
                static_cast<unsigned long long>(hits));
        readsSaid = reads, saidAt = now;
    }
}
void no_dlss_check() {
    static ace::NoDlssWatch watch;
    static ace::FramegenNoticeState state;
    static ace::LiveSeen fsrCalls;
    static ULONGLONG checkedAt = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - checkedAt < 250 || !mv.table || !reaches(mv.table, &SqvfrD3D12MultiView::count)) return;
    checkedAt = now;
    const ace::NoDlss n = ace::no_dlss_step(watch, mv.table->count(SQVFR_MV12_DOUBLED_DRAWS),
                                            simqvfr::focus_ngx::game_evaluations(), now);
    noDlssNow.store(static_cast<uint8_t>(n), std::memory_order_relaxed);
    gameFsrCalls.store(ace::live_running(fsrCalls, simqvfr::game_fsr::totals().gameUpscales, now),
                       std::memory_order_relaxed);
    fsr_focus_step(now);
    // Frame generation's notice: no DLSS of ACE's and no FSR at Native AA, or no eye inputs copied by the core lately
    // (whatever ACE runs: a hand-over that doesn't reach it), while the multi-view draws.
    const bool fsrNative = fsrUpscales.load(std::memory_order_relaxed);
    bool eyesCopied = true;
    if (const SqvfrD3D12MultiView* t = multiview_framegen()) {
        SqvfrFramegenCaps caps{sizeof(SqvfrFramegenCaps)};
        t->framegen_caps(&caps);
        eyesCopied = caps.vectors != 0;
    }
    const bool dlss = n == ace::NoDlss::kDlss, drawing = n != ace::NoDlss::kNotDrawing;
    const bool wrong = (!dlss && !fsrNative) || !eyesCopied;
    static uint32_t lines = 0;
    switch (ace::framegen_notice_judge(state, mv.framegen, drawing, wrong, now)) {
        case ace::FramegenNoticeEvent::kFire: {
            ace::LiveEyesInputs in;
            live_inputs_now(&in);
            if (line_budget(lines, ace::kNoticeLines, "ace framegen: notice"))
                simqvfr::logf(
                    "ace framegen: notice: no frame generation inputs for %.0f s while the multi-view draws: %s%s; "
                    "no frames are generated, the headset notice says so (shown %llu time(s) this session)",
                    ace::kNoDlssHoldMs / 1000.0, ace::framegen_notice_why(dlss, fsrNative, sd.on, eyesCopied),
                    in.msaa ? " (its MSAA resolves counted)" : "", static_cast<unsigned long long>(state.fired));
            simqvfr::games::game_notice(utf8_of(kNoticeFramegenTitle).c_str(), utf8_of(kNoticeFramegenLine).c_str(),
                                        10000);
            break;
        }
        case ace::FramegenNoticeEvent::kClear:
            if (line_budget(lines, ace::kNoticeLines, "ace framegen: notice"))
                simqvfr::logf("ace framegen: notice: cleared (%s)",
                              !mv.framegen ? "frame generation off" : "its eye inputs reach the core again");
            break;
        default:
            break;
    }
}

// Focus textures (focus_textures_notice.h): the core's counters read a few times a second; a set made past the memory
// guard or a creation that failed shown in the headset, at most once a minute; a set past the guard within that minute
// shown at its end if the focus textures are still past the guard. A core without them answers 0.
ID3D12Device* noticeDevice = nullptr;  // the session's (the memory read for a held notice)
uint32_t noticeGuardPercent = 85;      // ace_multiview_vram_guard_percent, as the core's guard reads it
void focus_textures_notice_check() {
    static ace::FocusTexturesNoticeState state;
    static ULONGLONG checkedAt = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - checkedAt < 250 || !mv.table || !reaches(mv.table, &SqvfrD3D12MultiView::count)) return;
    checkedAt = now;
    ace::FocusTexturesReading r;
    // (focus AA's FSR contexts past the guard too, ACE's FSR handed over: the same cost of the focus size)
    r.past = mv.table->count(SQVFR_MV12_FOCUS_TEXTURES_PAST_GUARD) +
             (ff.on ? mv.table->count(SQVFR_MV12_FOCUS_FSR_PAST_GUARD) : 0);
    r.failed = mv.table->count(SQVFR_MV12_FOCUS_TEXTURES_FAILED);
    r.made = mv.table->count(SQVFR_MV12_FOCUS_TEXTURES_MADE);
    // (the memory notice speaks of the focus size: shown when a size was just sent, or at DLAA where the focus textures
    // exist only for the size; a mode below DLAA makes its own set, which isn't the focus size's doing)
    float sentShare = 1.0f;
    {
        std::lock_guard<std::mutex> hold(mv.modeLock);
        sentShare = mv.mode.sent;
    }
    r.sizeCause = sentShare >= 1.0f || now - mv.sizeSentMs <= ace::kNoticeSizeCauseMs;
    uint64_t used = 0, budget = 0;
    if (state.held) {  // (only while one waits for the gap's end: is the memory still past the guard?)
        r.memoryKnown = simqvfr::focus_ngx::video_memory(noticeDevice, used, budget) && budget;
        r.memoryPast = r.memoryKnown && noticeGuardPercent &&
                       used > budget / 100 * noticeGuardPercent + budget % 100 * noticeGuardPercent / 100;
    }
    const auto memoryText = [&] {
        char t[128];
        if (r.memoryKnown)
            std::snprintf(t, sizeof(t), "the process uses %llu of %llu MB (budget), the guard %u%% allows %llu MB",
                          static_cast<unsigned long long>(used >> 20), static_cast<unsigned long long>(budget >> 20),
                          noticeGuardPercent,
                          static_cast<unsigned long long>((budget / 100 * noticeGuardPercent) >> 20));
        else
            std::snprintf(t, sizeof(t), "the memory not known (the counters decide)");
        return std::string(t);
    };
    switch (ace::focus_textures_notice_step(state, r, now, 60000)) {
        case ace::FocusTexturesNotice::kMemory:
            simqvfr::logf(
                "ace multiview: focus textures notice: made past the memory guard (%llu time(s) so far): the headset "
                "notice says the focus size needs more video memory than is free",
                static_cast<unsigned long long>(r.past));
            simqvfr::games::game_notice(utf8_of(ace::kNoticeFocusMemoryTitle).c_str(),
                                        utf8_of(ace::kNoticeFocusMemoryLine).c_str(), 8000);
            break;
        case ace::FocusTexturesNotice::kMemoryLate:
            simqvfr::logf(
                "ace multiview: focus textures notice: a set made past the memory guard held %.0f s by the gap, still "
                "past the guard: shown (%llu time(s) so far; %s)",
                state.heldMs / 1000.0, static_cast<unsigned long long>(r.past), memoryText().c_str());
            simqvfr::games::game_notice(utf8_of(ace::kNoticeFocusMemoryTitle).c_str(),
                                        utf8_of(ace::kNoticeFocusMemoryLine).c_str(), 8000);
            break;
        case ace::FocusTexturesNotice::kMemoryDropped:
            simqvfr::logf(
                "ace multiview: focus textures notice: a set made past the memory guard held %.0f s, no longer past "
                "the guard: not shown (%s%s)",
                state.heldMs / 1000.0, r.made != state.heldMade ? "a set made since, not past the guard; " : "",
                memoryText().c_str());
            break;
        case ace::FocusTexturesNotice::kFailed:
            simqvfr::logf(
                "ace multiview: focus textures notice: not made (%llu failure(s) so far): the focus view drawn at "
                "slice "
                "1's smaller size; the headset notice says so",
                static_cast<unsigned long long>(r.failed));
            simqvfr::games::game_notice(utf8_of(ace::kNoticeFocusFailedTitle).c_str(),
                                        utf8_of(ace::kNoticeFocusFailedLine).c_str(), 8000);
            break;
        default:
            break;
    }
}

// The replay's own switches, as the layer's config read them before they moved here (layer/config.cpp).
simqvfr::ReplayFocusSettings read_switches(const FocusImagesStart& s) {
    const wchar_t* ini = s.ini ? s.ini : L"";
    const UINT api = s.apiPath ? 1u : 0u;
    simqvfr::ReplayFocusSettings f;
    f.boxFraction = s.boxFraction;
    f.boxFractionY = s.boxFractionY;
    f.pixelScale = s.pixelScale;
    f.pixelScaleY = s.pixelScaleY;
    f.post = s.post;
    f.dlss = s.dlss;
    f.dlssScale = s.dlssScale;
    f.saveFirst = read_uint(ini, L"replay_save_first", 1800);
    f.saveEvery = std::max(1u, read_uint(ini, L"replay_save_every", 900));
    f.saveCount = read_uint(ini, L"replay_save_count", 0);
    wchar_t targets[16] = {};
    GetPrivateProfileStringW(L"experiment", L"replay_targets", api ? L"all" : L"depth", targets, 16, ini);
    f.allTargets = _wcsicmp(targets, L"all") == 0;
    f.tiles = read_uint(ini, L"replay_tiles", api) != 0;
    f.fog = static_cast<int>(read_uint(ini, L"replay_fog", api * 2));
    // The OIT composite makes its inputs' twins itself when no list made them since a rebuild (7aa8bf7e). On: with
    // forgotten view records held until the GPU is past them (b380ba1f), 4 live applies incl. the main menu ran clean
    // with fog and OIT at 1.00 every window (settings8-oit run; glass fine in the headset). 0 turns
    // it off (transparents then wait for ACE's own per-eye OIT list to come back after a settings change).
    f.oitOwnTwins = read_uint(ini, L"replay_oit_own_twins", 1) != 0;
    f.shadows = static_cast<int>(read_uint(ini, L"replay_shadows", api));
    f.shadowJitter = read_uint(ini, L"replay_shadow_jitter", 1) != 0;
    f.screenShadow = simqvfr::replay_detail::screen_shadow_mode(read_uint(ini, L"replay_screen_shadow", 1));
    f.transparents = static_cast<int>(read_uint(ini, L"replay_transparents", api));
    f.costAb = read_uint(ini, L"replay_cost_ab", 0) != 0;
    f.sky = read_uint(ini, L"replay_sky", api) != 0;
    f.tyres = read_uint(ini, L"replay_tyres", 1) != 0;
    f.flagsWidth = read_uint(ini, L"replay_flags_width", 1) != 0;
    f.depthFade = read_uint(ini, L"replay_depth_fade", 1) != 0;
    f.fixation = read_uint(ini, L"replay_fixation", 1) != 0;
    // Each focus replay right after its own ACE list, reading ACE's buffers as that list did; 0: after the batch.
    f.interleave = read_uint(ini, L"replay_interleave", 1) != 0;
    f.brightSteps = static_cast<int>(read_uint(ini, L"ace_brightness_steps", 0));
    f.rightAtmo = read_uint(ini, L"replay_right_atmo", 1) != 0;
    f.rightOwn = read_uint(ini, L"replay_right_eye_own", 0) != 0;
    f.rightSkyFog = static_cast<int>(std::min(2u, read_uint(ini, L"replay_right_sky_fog", 1)));
    f.constDump = std::min(4u, read_uint(ini, L"replay_const_dump", 0));
    f.constDumpFirst = std::max(1u, read_uint(ini, L"replay_const_dump_first", 3600));
    f.diagMode = static_cast<int>(read_uint(ini, L"replay_diag", 0));
    f.diag = f.diagMode == 1;
    f.gpuSteps = read_uint(ini, L"replay_gpu_steps", 0) != 0;
    f.maskAb = read_uint(ini, L"replay_mask_ab", 0) != 0 && f.gpuSteps;
    f.recordTiming = read_uint(ini, L"replay_record_timing", 0) != 0;
    f.barrierTrace = read_uint(ini, L"ace_replay_barrier_trace", 0) != 0;
    f.dredMarks = read_uint(ini, L"dred", 0) != 0;  // (the core reads it too: its DRED report)
    f.opCensus = read_uint(ini, L"replay_op_census", 0) != 0;
    f.cullProbe = read_uint(ini, L"replay_cull_probe", 0) != 0;
    f.cull = static_cast<int>(read_uint(ini, L"replay_cull", api * 2));
    f.atmosphere = static_cast<int>(read_uint(ini, L"replay_atmosphere", api * 4));
    // Diagnostics that write pictures by themselves, time the GPU or change the picture to measure it run only in a
    // Detailed logs launch, whatever the ini says.
    if (!simqvfr::log_debug()) {
        f.saveCount = 0;
        f.gpuSteps = f.cullProbe = f.costAb = f.maskAb = f.recordTiming = false;
        if (f.cull == 3)  // the alternating A/B: the culling simply on
            f.cull = 2;
    }
    return f;
}

class AceFocusImages final : public simqvfr::FocusImages {
public:
    void early(const FocusImagesStart& s) override {
        const wchar_t* ini = s.ini ? s.ini : L"";
        const UINT api = s.apiPath ? 1u : 0u;
        // ACE's fingerprints (fingerprint_gate.h): already started by `allowed` on the API path, here for the replay
        // probes on their own (a research mode); ACE's root signatures read as it makes them, from before its device.
        if (!s.apiPath)
            simqvfr::ace_fingerprints_start(ini);
        // [experiment] ace_fsr_watch=1 (a diagnostic, off by default): ACE's own ffx-api calls logged as "game fsr:"
        // lines, never changed (probe/game_fsr.h). 0: no hook, no line.
        if (read_uint(ini, L"ace_fsr_watch", 0) != 0)
            simqvfr::game_fsr::start("ACE (ace_fsr_watch=1)", simqvfr::ace_fingerprints_closed()
                                                                  ? "ACE's fingerprints are closed (pass-through)"
                                                                  : nullptr);
        // The multi-view service's hooks before ACE's fingerprint hooks: those (installed after, so called first) still
        // read ACE's root signatures as ACE made them, before our parameter is appended. On unless 0 (0: the replay, the
        // launcher's Render path card on the Game tab). With Sim-QVFR's frame generation on, the core supplies its
        // inputs on the multi-view path (framegen_view); a core without that entry (an older one) leaves the default to
        // the replay, whose NGX hooks copy ACE's DLSS vectors.
        const bool fgWanted = s.mode == 3 && simqvfr::framegen_wanted(ini);
        const SqvfrD3D12MultiView* offered = multiview_table();
        const bool coreFramegen = reaches(offered, &SqvfrD3D12MultiView::framegen_view) &&
                                  reaches(offered, &SqvfrD3D12MultiView::framegen_caps);
        // What the core's inputs need (the core checks them again at its start): stage post, its focus aa (the
        // player's focus_aa, on by default on this path) and an eye hand-over: our observer after ACE's DLSS
        // (focus_aa_dlss, through set_focus_upscaler) or ACE's FSR's (ace_focus_fsr). Any missing: the multi-view path
        // can't hand frame generation vectors, so the default is the replay, whose NGX hooks copy ACE's DLSS vectors.
        const char* providerWhy =
            !offered        ? "this core has no multi-view service"
            : !coreFramegen ? "this core has no framegen_view (an older core)"
            : !reaches(offered, &SqvfrD3D12MultiView::set_focus_upscaler) ? "this core has no set_focus_upscaler"
            : read_uint(ini, L"ace_multiview_post", 1) == 0               ? "ace_multiview_post=0"
            : read_uint(ini, L"focus_aa", 1) == 0
                ? "focus_aa=0"
                : ace::framegen_eyes_missing(read_uint(ini, L"focus_aa_dlss", 1) != 0, nvidia_adapter_present(),
                                             read_uint(ini, L"ace_focus_fsr", 1) != 0);
        const bool replayForFramegen = fgWanted && providerWhy;
        const bool multiview = read_uint(ini, L"ace_multiview", replayForFramegen ? 0 : 1) != 0;
        if (replayForFramegen && !key_set(ini, L"ace_multiview"))
            simqvfr::logf(
                "ace multiview: not on by default here: Sim-QVFR's frame generation is on and the multi-view path "
                "can't supply its inputs (%s); the replay runs, its NGX hooks copy ACE's DLSS vectors (ace_multiview=1 "
                "asks for the multi-view path all the same, without frame generation's vectors)",
                providerWhy);
        else if (replayForFramegen && multiview)
            simqvfr::logf(
                "ace multiview: ace_multiview=1 set with Sim-QVFR's frame generation on, but the multi-view path can't "
                "supply its inputs (%s): frame generation gets NO vectors this launch (ace_multiview=0, or the "
                "default, runs the replay with them)",
                providerWhy);
        else if (fgWanted && multiview)
            simqvfr::log_line(
                "ace multiview: Sim-QVFR's frame generation is on: the multi-view path runs and asks the core for its "
                "inputs (the \"ace framegen: multi-view:\" lines below say whether it supplies them)");
        // The multi-view path's own defaults (focus aa with our DLSS) apply only where it can start; a key the player
        // set is taken as set. A default that the path then doesn't use is dropped below, so the replay runs as before.
        const bool mvWanted = multiview && s.mode == 3 && s.compose && !simqvfr::ace_fingerprints_closed() &&
                              multiview_table() != nullptr;
        const bool aaSet = key_set(ini, L"focus_aa");
        // [experiment] focus_aa=1: no NGX hook of ours anywhere in ACE for the process (the multi-view path, the
        // replay's DLSS and frame generation's alike): the core's FSR anti-aliases the focus views instead.
        bool focusAa = read_uint(ini, L"focus_aa", mvWanted ? 1 : 0) != 0;
        // [experiment] focus_aa_dlss=1 (with focus_aa=1): our DLSS as focus_aa's upscaler (StrictDlss), NGX's exports
        // detoured as the replay route has them (ACE's exposure read from its evaluations); FSR its fallback.
        bool focusDlss = focusAa && read_uint(ini, L"focus_aa_dlss", mvWanted ? 1 : 0) != 0;
        simqvfr::logf(
            "ace multiview: defaults: focus_aa=%d (%s), focus_aa_dlss=%d, ace_multiview=%d (%s)", focusAa ? 1 : 0,
            aaSet      ? "set by the player"
            : mvWanted ? "on with the multi-view path"
                       : "off: the replay runs",
            focusDlss ? 1 : 0, multiview ? 1 : 0, key_set(ini, L"ace_multiview") ? "set by the player" : "the default");
        if (focusAa && !focusDlss && (aaSet || !mvWanted)) simqvfr::focus_ngx::forbid();
        if (multiview && (s.mode != 3 || !s.compose)) {
            simqvfr::logf(
                "ace multiview: ace_multiview=1 ignored: it needs the API path composing (mode %d, compose %d)", s.mode,
                s.compose ? 1 : 0);
        } else if (multiview && simqvfr::ace_fingerprints_closed()) {
            // (ace.md: an ACE build the fingerprints don't know runs as without Sim-QVFR, never with our hooks on it)
            simqvfr::log_line(
                "ace multiview: ace_multiview=1 not started: ACE's fingerprints are closed (pass-through)");
        } else if (multiview) {
            const SqvfrD3D12MultiView* t = multiview_table();
            // A/B switches for a test run: ace_multiview_second_draw=0 (no focus pass), ace_multiview_bind=0 (the room
            // never bound); ace_multiview_census=1: each second, the stereo passes' draws without a twin by pipeline.
            SqvfrD3D12MultiViewStart start{
                sizeof(SqvfrD3D12MultiViewStart), 0, 0, read_uint(ini, L"ace_multiview_debug", 0) != 0,
                read_uint(ini, L"ace_multiview_second_draw", 1) == 0, read_uint(ini, L"ace_multiview_bind", 1) == 0,
                read_uint(ini, L"ace_multiview_census", 0) != 0, read_uint(ini, L"ace_multiview_rooms", 1) == 0,
                read_uint(ini, L"ace_multiview_root", 1) == 0,
                // A/B of the launch: twins from ACE's first frame on, one thread (as run 4)
                read_uint(ini, L"ace_multiview_twins_after_first_frame", 0) != 0,
                read_uint(ini, L"ace_multiview_twin_threads", 0)};
            // F1b's stages (each on by default; 0 for an A/B run): ace_multiview_post (ACE's post and compute passes
            // made again on slice 1; the focus image then its final output), ace_multiview_per_eye, ace_multiview_dlss.
            start.stages = (read_uint(ini, L"ace_multiview_post", 1) ? SQVFR_MV12_STAGE_POST : 0u) |
                           (read_uint(ini, L"ace_multiview_per_eye", 1) ? SQVFR_MV12_STAGE_PER_EYE : 0u) |
                           (read_uint(ini, L"ace_multiview_dlss", 1) ? SQVFR_MV12_STAGE_DLSS : 0u);
            // The focus views' temporal AA by the core ([experiment] focus_aa=1): where ACE copies its DLSS output for
            // an eye back into its room, from the inputs it copied out (HDR, depth 1 near: ACE's DLSS flags), the jitter
            // read from its stereo shaders' two projections. No NGX hook of ours then (ACE's own NGX runs untouched).
            // ACE's DLSS inputs (its NGX calls as logged before: create flags 0xb, MV scale 1,1): HDR colour, depth 1 near,
            // vectors in render pixels.
            if (focusAa) {
                start.focusAa = SQVFR_FOCUS_AA_AUTO | SQVFR_FOCUS_AA_HDR | SQVFR_FOCUS_AA_DEPTH_INVERTED;
                start.focusAaMotionScale[0] = start.focusAaMotionScale[1] = 1.0f;
            }
            if (focusDlss && reaches(t, &SqvfrD3D12MultiView::set_focus_upscaler))
                start.focusAa |= SQVFR_FOCUS_AA_MOD_UPSCALER;
            // Focus screen masks ([experiment] focus_screen_masks, on unless 0): ACE's deferred shadows drawn for
            // the focus views and its materials' shadow reads pointed there (the core finds both by structure).
            start.screenMasks = read_uint(ini, L"focus_screen_masks", 1) != 0 ? 1 : 0;
            // Lower periphery texture detail: the twins carry the per-view mip bias; the player's switch and levels
            // are the core's, live (0 until on: ACE's own detail).
            start.peripheryMip = 1;
            // ACE's flags pass draws a half-resolution stereo pair into its full-width flags target, which its
            // transparency composite reads at the pixel (the car's mask for the spray): widened by the core.
            start.widenQuarterStereo = 1;
            // Focus textures (the player's [experiment] ace_multiview_focus_textures decides): this mod takes the
            // focus sources as focus textures (sized from rect, never barriered by us; SDK "Focus textures").
            start.focusTextures = 1;
            // Live eyes (the player's [experiment] ace_multiview_live_eyes decides): the periphery live, downward from
            // the launch size; held by live_eyes_hold until ACE's own passes are resized.
            start.liveEyes = reaches(t, &SqvfrD3D12MultiView::drawn_eye_region) ? 1 : 0;
            // ACE's spectator mirror copies its submitted eye image whole: the core stretches the live region there.
            start.liveMirror = start.liveEyes;
            start.focusMask = 1;  // (the corner mask: the player's [experiment] multiview_focus_mask turns it on)
            // Frame generation's inputs from the core (its eyes' at ACE's DLSS call through our observer, focus_aa_dlss,
            // or at ACE's FSR dispatch through the FSR hook's, ace_focus_fsr: the focus views' from focus_aa).
            const char* eyesMissing = ace::framegen_eyes_missing(focusDlss, nvidia_adapter_present(),
                                                                 focusAa && read_uint(ini, L"ace_focus_fsr", 1) != 0);
            start.framegen = fgWanted && !providerWhy && !eyesMissing ? 1 : 0;
            if (fgWanted && !start.framegen)
                simqvfr::logf(
                    "ace framegen: multi-view: the core's frame generation inputs NOT asked: %s; frame generation gets "
                    "NO vectors on this path",
                    providerWhy ? providerWhy : eyesMissing);
            if (start.screenMasks)
                simqvfr::log_line(
                    "ace multiview: focus screen masks: asked (focus_screen_masks=1): the core's screen masks line "
                    "says whether they run");
            if (!t) {
                simqvfr::log_line(
                    "ace multiview: ace_multiview=1 but this core has no D3D12 multi-view service: the replay runs");
            } else if (!t->early(&start)) {
                simqvfr::log_line(
                    "ace multiview: the core's multi-view service didn't start (its line above says why): the replay "
                    "runs");
            } else {
                mv.table = t;
                mv.framegen = start.framegen != 0;
                mv.debug = start.debugImage != 0;
                mv.post = (start.stages & SQVFR_MV12_STAGE_POST) != 0;
                mv.liveEyes = start.liveEyes != 0;
                if (mv.liveEyes) {
                    // (1 by default since ACE start 13: the cockpit x1.13-1.15 at periphery 15 without, x0.99 with)
                    const UINT exposureKey = read_uint(ini, L"ace_live_exposure_fix", 7777);  // (7777: not set)
                    mv.exposureFix = exposureKey != 0;
                    simqvfr::logf("ace multiview: live eyes: exposure fix %s (ace_live_exposure_fix=%u, %s)",
                                  mv.exposureFix ? "on" : "off", mv.exposureFix ? 1u : 0u,
                                  exposureKey == 7777 ? "the default" : "set in the ini");
                    give_live_constants(t, mv.exposureFix);
                    mv.exposureLog = read_uint(ini, L"ace_live_exposure_log", 0) != 0;
                    if (mv.exposureLog) give_exposure_probes(t, true);
                    // (the mod's off switch for live periphery under ACE's MSAA: live_msaa_trial.h)
                    mv.ini = ini;
                    mv.liveMsaaTrial = read_uint(ini, L"ace_live_msaa_trial", 1) != 0;
                    if (!mv.liveMsaaTrial)
                        simqvfr::log_line(
                            "ace multiview: live eyes: under ACE's MSAA off (ace_live_msaa_trial=0): its MSAA hold "
                            "stands, the launch size held while ACE's MSAA resolves run");
                    // ACE's own DLAA told each evaluation's region (its jitter in the region's pixels, a reset on a
                    // change): no feature of ours, its handle untouched.
                    mv.liveRegion = reaches(t, &SqvfrD3D12MultiView::list_eye_region);
                    if (mv.liveRegion) simqvfr::focus_ngx::set_live_region(&live_region_of);
                    simqvfr::logf("ace multiview: live eyes: ACE's DLAA %s",
                                  mv.liveRegion
                                      ? "evaluates the region in its launch-size textures (its jitter and reset told "
                                        "per evaluation by the core's list_eye_region, its values put back after)"
                                      : "can't be told the region (this core has no list_eye_region): the launch "
                                        "size holds");
                }
                if (focusDlss && (start.focusAa & SQVFR_FOCUS_AA_MOD_UPSCALER) &&
                    t->set_focus_upscaler(&strict_upscale, nullptr)) {
                    sd.on = true;
                    sd.drawnX =
                        std::clamp(read_uint(ini, L"ace_multiview_dlss_jitter_x_percent", 50), 10u, 200u) / 100.0f;
                    sd.probe = read_uint(ini, L"ace_focus_dlss_probe", 0) != 0;  // (a diagnostic: off by default)
                    sd.premake.store(read_uint(ini, L"ace_focus_dlss_premake", 1) != 0);
                    simqvfr::logf(
                        "ace multiview: focus dlss: premake %s (ace_focus_dlss_premake=%d): %s",
                        sd.premake ? "on" : "off", sd.premake ? 1 : 0,
                        sd.premake ? "the features for the size the core draws next made while the size before is "
                                     "drawn (a core without focus_size_next: at its first call, as before)"
                                   : "each feature made at its first call, a new DLAA size after its rest");
                    if (sd.probe)
                        simqvfr::log_line(
                            "ace multiview: focus dlss: probe on (ace_focus_dlss_probe=1): NGX's optimal settings for "
                            "each focus mode queried on our feature's parameters, once per output size (two at most)");
                    simqvfr::focus_ngx::set_after_evaluation(&strict_after_eval);
                    simqvfr::focus_ngx::preload();  // NGX's exports detoured before ACE makes its DLSS (as the replay)
                    simqvfr::log_line(
                        "ace multiview: focus dlss: on (focus_aa_dlss=1): our DLSS (DLAA, ACE's flags, presets and "
                        "exposure) on each focus view inside the core's focus aa, exact states only; FSR the fallback");
                } else if (focusDlss) {
                    simqvfr::log_line(
                        "ace multiview: focus dlss: off: this core has no set_focus_upscaler (FSR only); no NGX hook "
                        "of ours");
                    simqvfr::focus_ngx::forbid();
                }
                // [experiment] ace_focus_fsr (on by default; 0 off, the FSR hooks too): ACE's own FSR at Native AA
                // handed to the core's focus AA through the FSR hook's observer (fsr_focus.h).
                if (read_uint(ini, L"ace_focus_fsr", 1) != 0) {
                    const char* no = !focusAa ? "focus_aa=0 (the core's focus AA is what ACE's FSR is handed to)"
                                     : !reaches(t, &SqvfrD3D12MultiView::focus_aa_after_upscaler)
                                         ? "this core has no focus_aa_after_upscaler"
                                         : nullptr;
                    if (no) {
                        simqvfr::logf("ace focus fsr: off (ace_focus_fsr on, the default, but %s)", no);
                    } else {
                        ff.on = true;
                        ff.drawnX =
                            std::clamp(read_uint(ini, L"ace_multiview_dlss_jitter_x_percent", 50), 10u, 200u) / 100.0f;
                        ff.flipKey = read_uint(ini, L"ace_focus_fsr_jitter_flip", 0);
                        ff.sign = ff.flipKey ? -1.0f : 1.0f;
                        simqvfr::game_fsr::set_observer(&fsr_observe);
                        // (live periphery under ACE's FSR: the editor, idle with ace_live_fsr_trial=0 or not live)
                        if (mv.liveRegion) {
                            fl.installed = true;
                            {
                                std::lock_guard<std::mutex> hold(fl.lock);
                                fl.book.set_key(ace::live_fsr_trial_on(
                                    read_uint(ini, L"ace_live_fsr_trial", ace::kLiveFsrTrialDefault)));
                            }
                            simqvfr::game_fsr::set_editor({&fsr_live_before, &fsr_live_scope});
                            simqvfr::logf(
                                "ace multiview: live eyes: under ACE's FSR %s (ace_live_fsr_trial=%d); the core's "
                                "scope for its passes %s",
                                fsr_live_key() ? "the trial on: ACE's FSR told the region on a copy while live"
                                               : "the trial off: ACE's FSR hold stands",
                                fsr_live_key() ? 1 : 0,
                                reaches(t, &SqvfrD3D12MultiView::live_upscaler_scope) ? "offered"
                                                                                      : "NOT offered (an older core)");
                        }
                        simqvfr::game_fsr::start("ACE (ace_focus_fsr, on by default)",
                                                 simqvfr::ace_fingerprints_closed()
                                                     ? "ACE's fingerprints are closed (pass-through)"
                                                     : nullptr,
                                                 read_uint(ini, L"ace_fsr_watch", 0) != 0);
                        simqvfr::logf(
                            "ace focus fsr: on (ace_focus_fsr, on by default; 0 turns it off): ACE's own FSR upscale "
                            "dispatches at Native AA handed "
                            "to the core's focus AA (its FSR on each focus view, the Focus views mode the player's); "
                            "below Native AA the focus views stop with a notice; the jitter ACE tells FSR handed x "
                            "%.2f in x (%.0f%% drawn), x %.2f in y (ace_focus_fsr_jitter_flip=%u: %s); the restart "
                            "entry %s",
                            ff.sign * ff.drawnX, ff.drawnX * 100, ff.sign, ff.flipKey,
                            ff.flipKey ? "negated, the sign before: the core's measured jitter disagrees with it"
                                       : "as told, the sign the core measures from the drawn projections",
                            reaches(t, &SqvfrD3D12MultiView::focus_aa_restart) ? "offered"
                                                                               : "NOT offered (an older core)");
                    }
                } else {
                    simqvfr::log_line(
                        "ace focus fsr: off (ace_focus_fsr=0): ACE's own FSR isn't handed to the core's focus AA and "
                        "its FSR calls aren't hooked (the focus views get no anti-aliasing under ACE's FSR)");
                }
                // (after both hand-overs started: either one gives frame generation its eyes' inputs)
                if (mv.framegen && !ace::framegen_eyes_started(sd.on, ff.on, nvidia_adapter_present())) {
                    // (the core's start already has framegen=1: with no eye copy ever made it copies no focus view
                    // either, and its caps say no vectors)
                    mv.framegen = false;
                    simqvfr::log_line(
                        "ace framegen: multi-view: frame generation's inputs off: our observer after ACE's DLSS didn't "
                        "start (and ACE's FSR hand-over carries them alone only on a PC with no NVIDIA adapter); "
                        "frame generation gets NO vectors on this path (the core copies nothing without its eye "
                        "inputs)");
                } else if (mv.framegen) {
                    ace::set_framegen_ini(ini);
                    simqvfr::logf(
                        "ace framegen: multi-view: the core supplies frame generation's inputs (%s%s%s; the focus "
                        "views' from focus_aa)",
                        sd.on ? "ACE's DLSS vectors, depth and bias mask copied at its call" : "",
                        sd.on && ff.on ? "; " : "",
                        ff.on ? "ACE's FSR vectors and depth copied at its dispatch at Native AA, its vectors made "
                                "render px by the core (no reactive mask: ACE's FSR is handed none)"
                              : "");
                }
                if (focusAa) {
                    simqvfr::logf(
                        "ace multiview: focus aa: on (focus_aa=1): the core anti-aliases each focus view (FSR) where "
                        "its trigger sites are seen (the per-second line names them); %s%s",
                        sd.on ? "our DLSS as its upscaler (focus_aa_dlss=1, NGX's exports detoured as the replay has "
                                "them; stage 3 off)"
                              : "our NGX stage off (no NGX hook of ours)",
                        reaches(t, &SqvfrD3D12MultiView::focus_aa) ? "" : "; this core has no focus_aa: nothing done");
                } else if ((start.stages & SQVFR_MV12_STAGE_DLSS) && mv.post &&
                           reaches(t, &SqvfrD3D12MultiView::focus_hand_back)) {
                    fd.on = true;
                    fd.jitterMode = read_uint(ini, L"ace_multiview_dlss_jitter", 0) ? 1 : 0;
                    fd.drawnX =
                        std::clamp(read_uint(ini, L"ace_multiview_dlss_jitter_x_percent", 50), 10u, 200u) / 100.0f;
                    // (+1 each: the remap scales the eye's jittered geometry into the focus view, same direction)
                    fd.sign[0] = read_uint(ini, L"ace_multiview_dlss_jitter_sign_x", 1) ? 1.0f : -1.0f;
                    fd.sign[1] = read_uint(ini, L"ace_multiview_dlss_jitter_sign_y", 1) ? 1.0f : -1.0f;
                    simqvfr::focus_ngx::set_after_evaluation(&multiview_after_dlss);
                    simqvfr::focus_ngx::preload();  // NGX's exports detoured before ACE makes its DLSS
                    simqvfr::logf(
                        "ace multiview: dlss: on (ace_multiview_dlss=1): each focus view upscaled by our own "
                        "feature after ACE's eye's (DLAA only); jitter mode %d (%s), x drawn %.0f%%, signs "
                        "%+.0f %+.0f",
                        fd.jitterMode, fd.jitterMode ? "our sequence swapped in" : "the eye's scaled by the density",
                        fd.drawnX * 100, fd.sign[0], fd.sign[1]);
                } else if (start.stages & SQVFR_MV12_STAGE_DLSS) {
                    simqvfr::log_line(
                        "ace multiview: dlss: ace_multiview_dlss=1 needs ace_multiview_post=1 and a core "
                        "with focus_hand_back: off");
                }
                ace::live_focus_start(mv.size, s.boxFraction, s.boxFractionY, s.pixelScale, s.pixelScaleY);
                ace::live_focus_said_differs(mv.said, mv.size);  // (the start's size: said by the line below)
                simqvfr::logf(
                    "ace multiview: on (ace_multiview=1): ACE's own stereo draws draw the focus views, no replay; "
                    "composed: %s; stages: post %d, per-eye %d, DLSS %d; box %.0f%%, %.2f focus pixels per eye pixel",
                    mv.debug  ? "ACE's scene colour, tonemapped by us (ace_multiview_debug=1)"
                    : mv.post ? "ACE's final pass made again on the focus views (its inputs: the core's post chain "
                                "line says which)"
                              : "nothing (the focus views are drawn but not composed)",
                    (start.stages & SQVFR_MV12_STAGE_POST) ? 1 : 0, (start.stages & SQVFR_MV12_STAGE_PER_EYE) ? 1 : 0,
                    (start.stages & SQVFR_MV12_STAGE_DLSS) ? 1 : 0, s.boxFraction * 100, s.pixelScale);
            }
        }
        if (!mv.table && read_uint(ini, L"ace_focus_fsr", 1) != 0)
            simqvfr::log_line(
                "ace focus fsr: not used (ace_focus_fsr on, the default): it needs ACE's multi-view path running (the "
                "lines above say why it isn't)");
        if (focusAa && !mv.table && !aaSet) {  // (a default of the multi-view path, which didn't start: dropped)
            focusAa = focusDlss = false;
            simqvfr::log_line(
                "ace multiview: focus aa: its default (on with the multi-view path) dropped: the path didn't start, "
                "the replay runs as before (its DLSS and frame generation as they were)");
        }
        if (focusAa && mv.table && !focusDlss && !aaSet)  // (the default's FSR only: no NGX hook of ours)
            simqvfr::focus_ngx::forbid();
        if (focusAa && !mv.table &&
            focusDlss)  // (focus_aa=1 without the service: no NGX hook of ours, as without dlss)
            simqvfr::focus_ngx::forbid();
        if (focusAa && !mv.table)
            simqvfr::log_line(
                "ace multiview: focus aa: off: it needs ACE's multi-view path running (ace_multiview=1, the API path "
                "composing, a core with the multi-view service: the lines above say which is missing); no NGX hook of "
                "ours either (focus_aa=1)");
        else if (focusAa && !reaches(mv.table, &SqvfrD3D12MultiView::focus_aa))
            simqvfr::log_line("ace multiview: focus aa: off: this core has no focus_aa (no NGX hook of ours either)");
        simqvfr::ace_fingerprints_early_hooks();
        // ACE's API path draws its focus views from ACE's single-pass stereo lists: on before ACE makes its renderer.
        if (s.compose && !simqvfr::ace_fingerprints_closed())
            simqvfr::ace_single_pass_stereo_on();
        if (s.mode == 3)  // [experiment] shader_dump: the core's dump of each pipeline's VS/PS (before ACE makes them)
            simqvfr::shader_dump_start(ini, "ACE's mod (the replay's pipelines)");
        if (mv.table)  // (the replay's early hooks, DLSS and frame generation below are the replay's: not installed)
            return;
        if (s.mode == 3 && read_uint(ini, L"replay_shader_capture", 0) != 0)
            simqvfr::replay_shader_capture_enable();  // (before the game makes its pipelines)
        if (s.mode == 3)
            simqvfr::replay_probe_early_swap_chain();  // before the game makes its window swap chain
        const bool sky = read_uint(ini, L"replay_sky", api) != 0, tiles = read_uint(ini, L"replay_tiles", api) != 0;
        const bool tyres = read_uint(ini, L"replay_tyres", 1) != 0;
        // The mirror of ACE's heap (replay_mirror.h): its hooks before the sky's, so theirs sit on top of ours and our
        // staging writes never reach them. replay_mirror=0 (a test): our slots in ACE's own heap, as before 2.0.1.
        if (s.mode == 3 && tiles && read_uint(ini, L"replay_mirror", 1) != 0)
            simqvfr::replay_mirror_early_hooks();
        else if (s.mode == 3 && tiles)
            simqvfr::log_line("replay mirror: replay_mirror=0 (a test): our slots in ACE's own heap, as before 2.0.1");
        // Before the game makes its device and loads its pipelines; the tiles need the pipeline hooks too (their pass
        // labels are dropped where the game makes a pipeline again).
        if (s.mode == 3 && (tiles || tyres)) simqvfr::replay_probe_early_sky((sky && tiles) || tyres);
        if (s.mode == 3)  // before the game makes its command signatures and buffers
            simqvfr::ace_amd_diag_early_hooks(read_uint(ini, L"dred", 0) != 0 ||
                                              read_uint(ini, L"replay_op_census", 0) != 0);
        if (s.mode == 3 && s.dlss) {
            // ACE's own DLSS switches: the share of ACE's x jitter NGX is told, and the eyes at DLAA in every mode.
            const double jitterX = std::clamp(read_uint(ini, L"replay_dlss_jitter_x_percent", 50), 10u, 200u) / 100.0;
            const bool dlaa = read_uint(ini, L"replay_dlss_periphery_dlaa", 0) != 0;
            // A live eye preset change remakes ACE's feature only with replay_dlss_eye_remake=1 (a remade K feature
            // smeared the right eye); otherwise it applies when ACE next makes its DLSS.
            const bool remake = read_uint(ini, L"replay_dlss_eye_remake", 0) != 0;
            simqvfr::focus_ngx::set_options(static_cast<float>(jitterX), dlaa, remake);
            // ACE draws the right eye's vertical jitter the other way round from the one its velocity packing and NGX
            // take: drawn with the left's sign in our copy of the stereo constants (replay_dlss_right_jitter_y_flip).
            // ACE 0.10 (single pass stereo a video setting): off by default. Its pass constants are not 0.9's: with the
            // flip on, ACE's own stereo draws read our copy of them and its right eye broke (aceport-bisect1, B vs run 1).
            const bool flipY =
                read_uint(ini, L"replay_dlss_right_jitter_y_flip", simqvfr::ace_single_pass_stereo_is_setting() ? 0 : 1) != 0;
            simqvfr::replay_probe_set_right_jitter_flip(flipY);
            // The right eye's DLSS from inputs of its own at x 0: preset K smeared the right eye read at x 778 of ACE's
            // double-wide targets (test 9).
            const bool ownInputs = read_uint(ini, L"replay_dlss_right_own_inputs", 1) != 0;
            simqvfr::focus_ngx::set_right_own_inputs(ownInputs);
            simqvfr::logf("experiment: API path DLSS: the right eye's DLSS %s",
                          ownInputs ? "from inputs of its own at x 0 (replay_dlss_right_own_inputs=1)"
                                    : "from ACE's double-wide inputs at their x offset");
            simqvfr::logf("experiment: API path DLSS: the right eye's vertical jitter %s",
                          flipY ? "drawn with the left eye's sign" : "as ACE draws it (replay_dlss_right_jitter_y_flip=0)");
            simqvfr::logf("experiment: API path DLSS: NGX told %.0f%% of ACE's horizontal jitter; periphery DLAA in every "
                          "in-game mode %s; a live eye preset %s", jitterX * 100, dlaa ? "on" : "off",
                          remake ? "remakes ACE's feature" : "waits for ACE's next feature");
            simqvfr::focus_ngx::preload();  // NGX's exports detoured before the game makes its DLSS features
        }
        // Frame generation (the core's): ACE's own DLSS vectors and depth copied after each of its evaluations
        // (focus_ngx set_framegen_copies), with or without the focus views' DLSS; NGX's exports detoured for it.
        if (s.mode == 3 && simqvfr::framegen_wanted(ini)) {
            if (focusAa) {
                simqvfr::log_line(
                    "ace framegen: off: frame generation copies ACE's DLSS vectors through NGX hooks of ours, and "
                    "focus_aa=1 allows none");
                return;
            }
            ace::set_framegen_ini(ini);
            simqvfr::focus_ngx::set_framegen_copies(true);
            simqvfr::log_line("ace framegen: frame generation asked for: ACE's DLSS vectors and depth copied after each of "
                              "its evaluations (none while ACE runs without DLSS: frame generation then stays off)");
            simqvfr::focus_ngx::preload();
        }
    }
    bool start(const FocusImagesStart& s) override {
        if (mv.table) {
            if (sd.on) {  // a new session: our creation list done, our features released, all made again
                std::lock_guard<std::mutex> hold(sd.lock);
                if (sd.fence && sd.fence->GetCompletedValue() < sd.fenceValue) {
                    if (HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
                        if (SUCCEEDED(sd.fence->SetEventOnCompletion(sd.fenceValue, done)))
                            WaitForSingleObject(done, 2000);
                        CloseHandle(done);
                    }
                }
                // (released while NGX still holds them; one from before an NGX shutdown is dropped: NGX freed it)
                for (StrictDlss::Eye& e : sd.eyes) {
                    simqvfr::focus_ngx::release(e.feature);
                    simqvfr::focus_ngx::release(e.pending);
                    e = StrictDlss::Eye{};
                }
                for (const auto& o : sd.old.old) simqvfr::focus_ngx::release(o.f);
                sd.old.old.clear();
                sd.made = sd.reused = sd.released = 0;  // (the log's counts are a session's)
                sd.queue = s.queue;
                sd.allocator.Reset();
                sd.list.Reset();
                sd.fence.Reset();
                sd.fenceValue = 0;
            }
            const bool on = reaches(mv.table, &SqvfrD3D12MultiView::session) && mv.table->session(s.device, s.queue);
            noticeDevice = s.device;
            if (s.ini) noticeGuardPercent = std::min(read_uint(s.ini, L"ace_multiview_vram_guard_percent", 85), 100u);
            simqvfr::logf("ace multiview: session %s", on ? "started" : "refused (the service's line above says why)");
            // The player's saved Focus views mode from the start (the menu's live changes come through set_size).
            static bool savedSaid = false;
            if (on && s.dlssScale > 0 && s.dlssScale < 1 && !std::exchange(savedSaid, true))
                simqvfr::logf(
                    "ace multiview: focus quality: the saved Focus views mode %.0f%% ([dlss] focus_scale) asked from "
                    "the start: below DLAA once the core's focus AA runs on both eyes (its focus upscale lines say)",
                    s.dlssScale * 100.0);
            if (on) focus_mode_ask(s.dlssScale);
            return on;
        }
        return simqvfr::replay_probe_start(s.device, s.mode, s.queue, read_switches(s));
    }
    void frame_end() override {
        if (!mv.table) return simqvfr::replay_probe_frame_end();
        dlaa_notice_check();
        focus_textures_notice_check();
        no_dlss_check();
        live_eyes_frame();
        live_keys_second();
        focus_size_now();  // (mv.sent: the size asked, or the one before while it waits for the one NGX budget)
        // The centres as set_gaze gave them, off each eye's forward axis (the compositor's way): the core places them.
        if (ace::live_focus_said_differs(mv.said, mv.sent)) {  // (once per live change, after set_size and set_box)
            const double boxY = ace::box_y_of(mv.sent), scaleY = ace::scale_y_of(mv.sent);
            simqvfr::logf(
                "ace multiview: live focus size: box %.1f%% x %.1f%%, %.2f x %.2f focus pixels per eye pixel (the "
                "focus views %.1f%% x %.1f%% of the eye's size)",
                mv.sent.box * 100, boxY * 100, mv.sent.scale, scaleY, mv.sent.box * mv.sent.scale * 100,
                boxY * scaleY * 100);
        }
        SqvfrD3D12MultiViewFrame f{
            sizeof(SqvfrD3D12MultiViewFrame), mv.sent.box, mv.sent.boxY, {}, mv.sent.scale, mv.sent.scaleY, 1};
        std::memcpy(f.centre, mv.centre, sizeof(f.centre));
        dlss_frame_shift(f.focusShift);  // (stage 3, jitter mode 1: our jitter in place of ACE's in the focus pass)
        f.renderScale = focus_mode_now();
        mv.table->frame(&f);
    }
    void set_gaze(const float (&ndc)[2][2]) override {
        if (mv.table) return static_cast<void>(std::memcpy(mv.centre, ndc, sizeof(mv.centre)));
        simqvfr::replay_probe_set_gaze(ndc);
    }
    void set_size(double k, double kY, double renderScale) override {
        if (mv.table) {  // k: the focus views' output share of the eye (box x density); 0 unchanged
            ace::live_focus_set_size(mv.size, k, kY);  // (the density from k and the box, whichever comes first)
            focus_mode_ask(renderScale);               // (the focus views' DLSS mode: sent once it rests)
            return;
        }
        simqvfr::replay_probe_set_size(k, kY, renderScale);
    }
    void set_box(double box, double boxY) override {
        if (mv.table) {
            ace::live_focus_set_box(mv.size, box, boxY);  // (the same focus pixels over another share of the eye)
            return;
        }
        simqvfr::replay_probe_set_box(box, boxY);
    }
    void set_eye_scale(double scale) override {
        if (!mv.table) return simqvfr::replay_probe_set_eye_scale(scale);
        if (mv.liveEyes) {
            mv.liveScale.store(scale);
            const char* hold = ace::live_eyes_hold(live_inputs_now());
            static const char* saidHold = nullptr;
            if (hold && scale < 0.995 && hold != saidHold)
                simqvfr::logf("ace multiview: live eyes: the periphery (%.0f%%) held at the launch size: %s",
                              scale * 100, hold);
            saidHold = hold && scale < 0.995 ? hold : nullptr;
            mv.table->set_eye_region(scale, scale, hold ? 1 : 0);
            return;
        }
        static bool said = false;
        if (!said && scale != 1.0) {
            said = true;
            simqvfr::logf(
                "ace multiview: the live periphery (%.0f%%) ignored: the eyes stay at their launch size in this mode",
                scale * 100);
        }
    }
    void set_stock(bool on) override {
        if (!mv.table) return simqvfr::replay_probe_set_stock(on);
        static bool said = false;
        if (!said && on) {
            said = true;
            simqvfr::log_line("ace multiview: the showcase's Stock ignored in this mode (the focus views stay drawn)");
        }
    }
    void set_eye_texture_match(double share, double mips) override {
        if (!mv.table) simqvfr::replay_probe_set_eye_texture_match(share, mips);
    }
    bool focus_image(FocusImage& out) override {
        if (mv.table) {
            void* image = nullptr;
            int32_t state = 0;
            if ((!mv.debug && !mv.post) || !reaches(mv.table, &SqvfrD3D12MultiView::debug_image) ||
                !mv.table->debug_image(&image, &state))
                return false;
            out.image = static_cast<ID3D12Resource*>(image);
            out.state = state;
            // The box and centres this image was drawn with (not the latest frame's): from a core that offers them.
            SqvfrD3D12MultiViewFrame drawn{sizeof(SqvfrD3D12MultiViewFrame)};
            if (reaches(mv.table, &SqvfrD3D12MultiView::debug_frame) && mv.table->debug_frame(&drawn) &&
                drawn.centreOffAxis) {
                out.box = drawn.box;
                out.boxY = drawn.boxY;
                std::memcpy(out.offset, drawn.centre, sizeof(out.offset));
            } else {
                out.box = mv.sent.box;
                out.boxY = mv.sent.boxY;
                std::memcpy(out.offset, mv.centre, sizeof(mv.centre));
            }
            // A new image only when ACE's passes copied new focus views (the compositor never shows a stale one).
            if (reaches(mv.table, &SqvfrD3D12MultiView::debug_serial)) out.serial = mv.table->debug_serial();
            // A smaller box asked that isn't drawn yet (its size rests or waits for its DLSS features): only its part
            // of this image composed, so the box shows at the size asked at once (FocusImage::drawnBox).
            const ace::LiveFocusSize asked = mv.size;
            const double dx = out.box, dy = out.boxY > 0 ? out.boxY : out.box;
            const double ax = asked.box, ay = ace::box_y_of(asked);
            const bool smaller = mv.sentSeen && ax > 0 && ay > 0 && (ax < dx - 1e-6 || ay < dy - 1e-6);
            static bool cropping = false;
            if (smaller) {
                out.drawnBox = dx, out.drawnBoxY = dy;
                out.box = std::min(ax, dx), out.boxY = std::min(ay, dy);
            }
            if (smaller != cropping) {
                cropping = smaller;
                if (smaller)
                    simqvfr::logf(
                        "ace multiview: live focus size: the box %.1f%% x %.1f%% shown at once, cut from the image "
                        "drawn "
                        "at %.1f%% x %.1f%% until the size asked is drawn",
                        out.box * 100, out.boxY * 100, dx * 100, dy * 100);
                else
                    simqvfr::log_line("ace multiview: live focus size: the box drawn at the size asked: no cut");
            }
            return true;
        }
        ID3D12Resource* image = nullptr;
        D3D12_RESOURCE_STATES state{};
        double box = 0, boxY = 0;
        float offset[2][2] = {};
        if (!simqvfr::replay_probe_focus_image(image, state, box, offset, &boxY))
            return false;
        out.image = image;
        out.state = static_cast<int>(state);
        out.box = box;
        out.boxY = boxY;
        std::memcpy(out.offset, offset, sizeof(offset));
        return true;
    }
    bool eye_region(float& fx, float& fy) override {
        if (mv.table) return mv.liveEyes && mv.table->drawn_eye_region(&fx, &fy) == 1;  // (the composed frame's region)
        return simqvfr::replay_probe_eye_region(fx, fy);
    }
    void eye_allow(bool composed) override {
        if (!mv.table) simqvfr::replay_probe_eye_allow(composed);
    }
    void gpu_scope(bool compositor) override {
        if (!mv.table) simqvfr::replay_probe_gpu_scope(compositor);
    }
    bool census(unsigned frames) override { return !mv.table && simqvfr::replay_probe_census(frames); }
    void set_live_diag(unsigned bits) override {
        if (!mv.table) simqvfr::replay_probe_set_live_diag(bits);
    }
    void set_dlss_presets(int eye, int focus) override { simqvfr::focus_ngx::set_presets(eye, focus); }
    bool dlss_state(simqvfr::FocusDlssState& out) override {
        const simqvfr::focus_ngx::State d = simqvfr::focus_ngx::state();
        out.seen = d.seen;
        out.forcedDlaa = d.forcedDlaa;
        out.gameQuality = d.gameQuality;
        out.width = d.width;
        out.height = d.height;
        out.outWidth = d.outWidth;
        out.outHeight = d.outHeight;
        out.eyePreset = d.eyePreset;
        out.focusPreset = d.focusPreset;
        out.focusRunning = d.focusRunning;
        // (the mode NGX refused: DLAA until another is asked; none under ACE's FSR handed over, which needs no NGX)
        out.focusRefusedScale = fsrUpscales.load(std::memory_order_relaxed) ? 0.0f : sd.refusedShare.load();
        if (mv.table && mv.liveEyes)  // why the eyes keep their launch size (set_eye_scale's hold), the menu's words
            out.liveHold = ace::live_eyes_hold_code(live_inputs_now());
        if (mv.table) {  // the game's anti-aliasing as ACE runs it, for the menu's Focus views words
            ace::LiveEyesInputs raw;
            live_inputs_now(&raw);
            const auto noDlss = static_cast<ace::NoDlss>(noDlssNow.load(std::memory_order_relaxed));
            const bool fsrCalls = gameFsrCalls.load(std::memory_order_relaxed);
            const auto fsrFocus = static_cast<ace::FsrFocus>(fsrFocusNow.load(std::memory_order_relaxed));
            out.gameAa = ace::game_aa_of(raw.msaa, raw.dlssSeen, noDlss, fsrCalls, fsrFocus);
            // (one line when the word changes between said words, and the first "not said": a menu-to-track trip,
            // DLSS -> not said -> DLSS, spends nothing; bounded: what the menu's Focus views row and notes follow)
            static std::mutex wordLock;
            static int32_t loggedAa = -1;
            static bool unsaidLogged = false;
            static uint32_t aaLines = 0;
            std::lock_guard<std::mutex> wordHold(wordLock);
            const bool say = out.gameAa != SQVFR_GAME_AA_UNKNOWN ? out.gameAa != loggedAa : !unsaidLogged;
            if (say && out.gameAa != SQVFR_GAME_AA_UNKNOWN) loggedAa = out.gameAa;
            if (say && out.gameAa == SQVFR_GAME_AA_UNKNOWN) unsaidLogged = true;
            if (say && line_budget(aaLines, 24, "ace multiview: menu word"))
                simqvfr::logf(
                    "ace multiview: menu word: the game's anti-aliasing told the core as %d (0 not said, 1 DLSS, 2 "
                    "MSAA, 3 FSR, 4 FSR at Native AA, 5 FSR below it): MSAA resolves %d, DLSS evaluating %d, no-DLSS "
                    "watch %d, ACE's FSR calls %d, the FSR handover %d",
                    out.gameAa, raw.msaa ? 1 : 0, raw.dlssSeen ? 1 : 0, static_cast<int>(noDlss), fsrCalls ? 1 : 0,
                    static_cast<int>(fsrFocus));
        }
        out.focusWaitScale = sd.waitShare.load();        // (the mode asked that waits for the one NGX budget)
        out.focusWaitWhy = sd.waitWhy.load();
        if (out.focusWaitScale <= 0 && sd.makeWaitShare.load() > 0)  // (sent, its feature waits at its creation)
            out.focusWaitScale = sd.makeWaitShare.load(), out.focusWaitWhy = 1;
        if (out.focusWaitScale > 0 && sd.jointWait.load() && sd.sizeWaitWhy.load())  // (both together: +4 +8)
            out.focusWaitWhy |= 4 | 8;
        if (out.focusWaitScale <= 0 && sd.sizeWaitWhy.load()) {  // (a focus size waits: +4, the mode asked now)
            std::lock_guard<std::mutex> hold(mv.modeLock);
            out.focusWaitScale = mv.mode.pending;
            out.focusWaitWhy = sd.sizeWaitWhy.load() | 4;
        }
        return true;
    }
    bool allowed(const wchar_t* ini, std::string& why) override { return simqvfr::ace_fingerprints_start(ini, &why); }
    bool take_off_notice() override { return simqvfr::ace_fingerprints_take_notice(); }
};

}  // namespace

simqvfr::FocusImages& focus_images() {
    static AceFocusImages images;
    return images;
}

bool fsr_upscales_now() {
    return fsrUpscales.load(std::memory_order_relaxed);
}

}  // namespace ace
