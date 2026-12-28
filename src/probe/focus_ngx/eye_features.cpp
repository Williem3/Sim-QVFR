// The NGX focus DLSS (src/probe/focus_ngx/): features of ours in place of the game's eye features (a live preset
// change, the live periphery), and the right eye evaluated from inputs of its own at x 0.

#include "../focus_ngx.h"
#include "state.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

#include "../../log.h"

#if defined(SIM_QVFR_NGX)

namespace simqvfr::focus_ngx {

namespace {

struct OwnCopy {
    ID3D12Resource* from = nullptr;  // the game's resource it was made for (by pointer and description)
    D3D12_RESOURCE_DESC fromDesc{};
    unsigned w = 0, h = 0;
    ID3D12Resource* ours = nullptr;  // (a reference held)
};
OwnCopy ownCopies[5];  // colour, motion, depth, output, bias mask; under `lock`
std::atomic<int> ownLogged{0};
std::vector<OldCopy> oldCopies;  // under `lock`
std::atomic<int> copiesMade{0};
// The churn guard's count: textures made within kChurnWindow evaluations of the one before (a live periphery change
// remakes a few at once, which is not churn; remade every few frames is).
std::atomic<int> copiesChurn{0};
std::atomic<uint64_t> lastCopyAt{0};
constexpr uint64_t kChurnWindow = 600;
// Ours for one input or the output: a texture of the game's format, w x h (made again when the game's changes).
ID3D12Resource* own_copy(int slot, ID3D12Resource* from, unsigned w, unsigned h, bool output) {
    OwnCopy& c = ownCopies[slot];
    const D3D12_RESOURCE_DESC d = from->GetDesc();
    const uint64_t now = evaluations.load();
    for (size_t i = 0; i < oldCopies.size();)
        if (now >= oldCopies[i].due) {
            oldCopies[i].ours->Release();
            oldCopies[i] = oldCopies.back();
            oldCopies.pop_back();
        } else {
            ++i;
        }
    if (c.ours && c.from == from && c.w == w && c.h == h && same_desc(c.fromDesc, d))
        return c.ours;
    if (c.ours)
        oldCopies.push_back({c.ours, now + 64});  // released 64 evaluations later, not while the GPU may use it
    c = {};
    const int count = copiesMade.fetch_add(1) + 1;
    if (count <= 16 || count % 100 == 0)
        logf("focus dlss: the right eye's own inputs: texture %d made (%d so far) for %s %ux%u", slot, count,
             name_of(from).c_str(), w, h);
    const uint64_t before = lastCopyAt.exchange(now);
    int churn = 1;
    if (before && now - before > kChurnWindow)
        copiesChurn.store(1);  // the last one was a while ago: a new burst, not churn
    else
        churn = copiesChurn.fetch_add(1) + 1;
    if (churn > 40) {  // made again and again: something keeps changing; stop rather than churn
        rightOwnInputs.store(false);
        log_line("focus dlss: the right eye's own inputs: textures made too often; off for this session");
        return nullptr;
    }
    ID3D12Device* device = nullptr;
    if (FAILED(from->GetDevice(IID_PPV_ARGS(&device))) || !device)
        return nullptr;
    D3D12_RESOURCE_DESC mine = d;
    mine.Width = w;
    mine.Height = h;
    mine.MipLevels = 1;
    mine.DepthOrArraySize = 1;
    mine.Flags = d.Flags & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    if (output)
        mine.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const HRESULT hr = device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &mine,
        output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
        IID_PPV_ARGS(&c.ours));
    device->Release();
    if (FAILED(hr)) {
        c = {};
        return nullptr;
    }
    c.from = from;
    c.fromDesc = d;
    c.w = w;
    c.h = h;
    return c.ours;
}

std::atomic<uint64_t> eyeLiveOut{0};    // set_eye_live_out

}  // namespace

namespace focus_ngx_impl {

// The live region at the output size of a feature with output `outW` x `outH`: the probe's whole-block one when it was
// worked out for this output, else the output x the render size's share.
void live_output(unsigned outW, unsigned outH, double fx, double fy, unsigned& ow, unsigned& oh) {
    const uint64_t o = eyeLiveOut.load(std::memory_order_relaxed);
    if (o && ((o >> 32) & 0xffff) == outW && (o >> 48) == outH) {
        ow = static_cast<unsigned>(o & 0xffff);
        oh = static_cast<unsigned>((o >> 16) & 0xffff);
        return;
    }
    ow = static_cast<unsigned>(std::lround(outW * fx));
    oh = static_cast<unsigned>(std::lround(outH * fy));
}

}  // namespace focus_ngx_impl

namespace {

// The eyes' preset changed while running: a feature of ours like the game's with that preset, recorded into the game's
// list ahead of its evaluation. The game's own feature stays (it releases it itself); an older replacement of ours is
// retired (released a few evaluations later), one per change would leak otherwise.
void retire_feature_later(NVSDK_NGX_Handle* handle);

}  // namespace

namespace focus_ngx_impl {

const NVSDK_NGX_Handle* eye_feature(ID3D12GraphicsCommandList* l, const NVSDK_NGX_Handle* h, bool& fresh) {
    // A live change of the eyes' preset waits for the game's next feature (`create` applies it): a feature of ours
    // remade mid-session with K smeared ACE's right eye. [experiment] replay_dlss_eye_remake=1 remakes.
    if (!eyeRemake.load())
        return h;
    const int want = eyePreset.load();
    GameFeature g;
    {
        AcquireSRWLockShared(&lock);
        const auto at = std::find_if(gameFeatures.begin(), gameFeatures.end(), [&](const GameFeature& f) { return f.game == h; });
        const bool found = at != gameFeatures.end();
        if (found)
            g = *at;
        ReleaseSRWLockShared(&lock);
        if (!found)
            return h;
    }
    if (g.preset == want)
        return g.ours ? g.ours : h;
    NVSDK_NGX_Handle* created = nullptr;
    const bool eyeDlaa = feature_is_dlaa(g.info.width, g.info.height, g.info.outWidth, g.info.outHeight);
    if (want != g.basePreset && !creation_budget(1, "the eyes' preset", true, nullptr, eyeDlaa))
        return g.ours ? g.ours : h;  // (the one budget: tried again at a later evaluation, what runs stays)
    if (want != g.basePreset) {
        const LifeShared life;  // a shutdown on another thread must not free NGX under the create
        Bag* b = nullptr;
        NVSDK_NGX_Result r = allocateFn(&b);
        if (ok(r) && b) {
            b->Set(NVSDK_NGX_Parameter_CreationNodeMask, g.creationMask);
            b->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, g.visibilityMask);
            b->Set(NVSDK_NGX_Parameter_Width, g.info.width);
            b->Set(NVSDK_NGX_Parameter_Height, g.info.height);
            b->Set(NVSDK_NGX_Parameter_OutWidth, g.info.outWidth);
            b->Set(NVSDK_NGX_Parameter_OutHeight, g.info.outHeight);
            b->Set(NVSDK_NGX_Parameter_PerfQualityValue, g.quality);
            b->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, g.info.flags);
            if (g.hasSubrects)
                b->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, g.subrects);
            for (int i = 0; i < 6; ++i) {
                if (want > 0)
                    b->Set(kPresetKeys[i], static_cast<unsigned>(want));
                else if (g.info.presetSet[i])
                    b->Set(kPresetKeys[i], g.info.presets[i]);
            }
            r = createOriginal(l, NVSDK_NGX_Feature_SuperSampling, b, &created);
            destroyFn(b);
        }
        logf("focus dlss: the eyes' (periphery's) feature %ux%u remade with preset %d (0: the game's own): result 0x%08x%s",
             g.info.width, g.info.height, want, static_cast<unsigned>(r), ok(r) && created ? "" : "; the feature before stays");
        if (!ok(r) || !created)
            created = g.ours;  // keep what ran; not tried again until the preset changes
        else
            fresh = true;
    } else {
        logf("focus dlss: the eyes' (periphery's) preset back to %d: the game's own feature runs again", want);
        fresh = true;
    }
    NVSDK_NGX_Handle* old = nullptr;
    AcquireSRWLockExclusive(&lock);
    for (GameFeature& f : gameFeatures)
        if (f.game == h) {
            if (f.ours != created)
                old = f.ours;
            f.preset = want;
            f.ours = created;
        }
    ReleaseSRWLockExclusive(&lock);
    retire_feature_later(old);  // replaced, or back to the game's own: the GPU may still run its last evaluation
    return created ? created : h;
}

}  // namespace focus_ngx_impl

namespace {

// Under no lock: a replaced feature of ours goes once `evaluations` has passed its due count.
void retire_feature_later(NVSDK_NGX_Handle* handle) {
    if (!handle)
        return;
    AcquireSRWLockExclusive(&lock);
    oldFeatures.push_back({handle, generation.load(), evaluations.load() + 16});
    ReleaseSRWLockExclusive(&lock);
}

}  // namespace

namespace focus_ngx_impl {

void release_old_features() {
    std::vector<OldFeature> due;
    AcquireSRWLockExclusive(&lock);
    const uint64_t now = evaluations.load();
    for (auto it = oldFeatures.begin(); it != oldFeatures.end();)
        if (it->due <= now) {
            due.push_back(*it);
            it = oldFeatures.erase(it);
        } else {
            ++it;
        }
    ReleaseSRWLockExclusive(&lock);
    if (due.empty())
        return;
    const LifeShared life;
    for (const OldFeature& o : due)
        if (o.generation == generation.load() && !guarded_release(o.handle, nullptr))
            logf("focus dlss: NGX faulted releasing a replaced feature (handle %p): caught", static_cast<const void*>(o.handle));
}

// The live periphery: a feature of ours like the game's `h`, at the size its eye is drawn now (the game's sizes x fx,
// fy), recorded into the game's list. Null when the game's feature isn't known or NGX refuses (the game's own
// evaluation then runs unchanged).
const NVSDK_NGX_Handle* live_feature(ID3D12GraphicsCommandList* l, const NVSDK_NGX_Handle* h, double fx, double fy, bool& fresh) {
    GameFeature g;
    {
        AcquireSRWLockShared(&lock);
        const auto at = std::find_if(gameFeatures.begin(), gameFeatures.end(), [&](const GameFeature& f) { return f.game == h; });
        const bool found = at != gameFeatures.end();
        if (found)
            g = *at;
        ReleaseSRWLockShared(&lock);
        if (!found)
            return nullptr;
    }
    // The preset the game's feature was made with (eye_feature: no live preset change unless it remakes).
    const int want = eyeRemake.load() ? eyePreset.load() : g.basePreset;
    const unsigned w = static_cast<unsigned>(std::lround(g.info.width * fx)), hgt = static_cast<unsigned>(std::lround(g.info.height * fy));
    unsigned ow = 0, oh = 0;
    live_output(g.info.outWidth, g.info.outHeight, fx, fy, ow, oh);
    if (g.live && g.liveW == w && g.liveH == hgt && g.liveOutW == ow && g.liveOutH == oh && g.livePreset == want)
        return g.live;
    if (g.liveW == w && g.liveH == hgt && g.liveOutW == ow && g.liveOutH == oh && g.livePreset == want)
        return nullptr;  // refused at this size before: not tried again until it changes
    if (!creation_budget(1, "the live periphery", true))
        return nullptr;  // (the one budget: the game's own evaluation runs, tried again once there is room)
    NVSDK_NGX_Handle* created = nullptr;
    Bag* b = nullptr;
    life_enter();
    NVSDK_NGX_Result r = allocateFn(&b);
    if (ok(r) && b) {
        b->Set(NVSDK_NGX_Parameter_CreationNodeMask, g.creationMask);
        b->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, g.visibilityMask);
        b->Set(NVSDK_NGX_Parameter_Width, w);
        b->Set(NVSDK_NGX_Parameter_Height, hgt);
        b->Set(NVSDK_NGX_Parameter_OutWidth, ow);
        b->Set(NVSDK_NGX_Parameter_OutHeight, oh);
        b->Set(NVSDK_NGX_Parameter_PerfQualityValue, g.quality);
        b->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, g.info.flags);
        b->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 1);
        for (int i = 0; i < 6; ++i) {
            if (want > 0)
                b->Set(kPresetKeys[i], static_cast<unsigned>(want));
            else if (g.info.presetSet[i])
                b->Set(kPresetKeys[i], g.info.presets[i]);
        }
        r = createOriginal(l, NVSDK_NGX_Feature_SuperSampling, b, &created);
        destroyFn(b);
    }
    life_leave();
    (ok(r) && created ? logd : logf)("focus dlss: live periphery: a feature of ours %ux%u -> %ux%u in place of the game's %ux%u -> %ux%u (preset %d, 0: "
         "the game's own): result 0x%08x%s",
         w, hgt, ow, oh, g.info.width, g.info.height, g.info.outWidth, g.info.outHeight, want, static_cast<unsigned>(r),
         ok(r) && created ? "" : "; the game's own evaluation runs on its whole eye");
    if (!ok(r))
        created = nullptr;
    NVSDK_NGX_Handle* old = nullptr;
    AcquireSRWLockExclusive(&lock);
    for (GameFeature& f : gameFeatures)
        if (f.game == h) {
            old = f.live;
            f.live = created;
            f.liveW = w;
            f.liveH = hgt;
            f.liveOutW = ow;
            f.liveOutH = oh;
            f.livePreset = want;
        }
    ReleaseSRWLockExclusive(&lock);
    retire_feature_later(old);
    fresh = fresh || created != nullptr;
    return created;
}

// The right eye from inputs of its own at x 0 (rightOwnInputs): its half of each input copied into ours, NGX given ours
// with bases 0, its output copied back into the game's at its base. The game's bag is left as it was.
// `outW` x `outH`: the output region when it isn't the feature's whole output (the live periphery's smaller eye).
NVSDK_NGX_Result evaluate_own(ID3D12GraphicsCommandList* l, const NVSDK_NGX_Handle* use, Bag* b, const EyeEval& e,
                              void* callback, unsigned outW, unsigned outH) {
    const unsigned rw = e.renderW, rh = e.renderH;
    const CreateInfo created = create_info();
    const unsigned ow = outW ? outW : created.outWidth ? created.outWidth : rw;
    const unsigned oh = outH ? outH : created.outHeight ? created.outHeight : rh;
    const bool depthOk = e.depth && !(e.depth->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const bool colorOk = e.color && e.color->GetDesc().SampleDesc.Count == 1;
    const bool motionOk = e.motion && e.motion->GetDesc().SampleDesc.Count == 1;
    AcquireSRWLockExclusive(&lock);
    ID3D12Resource* c = colorOk && rw ? own_copy(0, e.color, rw, rh, false) : nullptr;
    ID3D12Resource* m = motionOk && rw ? own_copy(1, e.motion, rw, rh, false) : nullptr;
    ID3D12Resource* d = depthOk && rw ? own_copy(2, e.depth, rw, rh, false) : nullptr;
    ID3D12Resource* o = e.output ? own_copy(3, e.output, ow, oh, true) : nullptr;
    const bool biasOk = e.bias && e.bias->GetDesc().SampleDesc.Count == 1 &&
                        !(e.bias->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    ID3D12Resource* bm = biasOk && rw ? own_copy(4, e.bias, rw, rh, false) : nullptr;
    ReleaseSRWLockExclusive(&lock);
    const unsigned biasBase[2] = {get_ui(b, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X),
                                  get_ui(b, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y)};
    // The states the game left each in (its last transition of it): not assumed. Until each has been seen in a
    // transition of the game's, the right eye runs as the game gave it.
    int st[5] = {-1, -1, -1, -1, -1};
    ID3D12Resource* const games[5] = {e.color, e.motion, e.depth, e.output, e.bias};
    ID3D12Resource* const ourList[5] = {c, m, d, o, bm};
    bool known = true;
    for (int k = 0; k < 5; ++k)
        if (ourList[k] && (st[k] = watched_state(k, games[k])) < 0)
            known = false;
    if (!known) {
        static std::atomic<int> waited{0};
        if (waited.fetch_add(1) < 2)
            logd("focus dlss: the right eye's own inputs wait for the game's transitions of its inputs (states not seen yet)");
        return evaluateOriginal(l, use, b, callback);
    }
    static std::atomic<bool> statesLogged{false};
    if (!statesLogged.exchange(true))
        logf("focus dlss: the right eye's inputs as the game left them: colour 0x%x, motion 0x%x, depth 0x%x, output 0x%x, "
             "bias mask 0x%x (-1: not ours)",
             st[0], st[1], st[2], st[3], st[4]);
    if (ownLogged.fetch_add(1) < 2)
        logf("focus dlss: the right eye from inputs of its own at x 0: colour %s, motion %s, depth %s, bias mask %s (its "
             "base %u,%u), output %s (render %ux%u, output %ux%u)",
             c ? "ours" : "the game's", m ? "ours" : "the game's", d ? "ours" : "the game's",
             bm ? "ours" : e.bias ? "the game's" : "none", biasBase[0], biasBase[1], o ? "ours" : "the game's", rw, rh, ow, oh);
    const D3D12_RESOURCE_STATES mine = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const struct {
        ID3D12Resource *ours, *game;
        const unsigned* base;
        const char *key, *bx, *by;
        int state;
    } in[4] = {{c, e.color, e.colorBase, NVSDK_NGX_Parameter_Color, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X,
                NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, st[0]},
               {m, e.motion, e.motionBase, NVSDK_NGX_Parameter_MotionVectors, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X,
                NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, st[1]},
               {d, e.depth, e.depthBase, NVSDK_NGX_Parameter_Depth, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X,
                NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, st[2]},
               {bm, e.bias, biasBase, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X,
                NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y, st[4]}};
    for (const auto& x : in) {
        if (!x.ours)
            continue;
        const auto was = static_cast<D3D12_RESOURCE_STATES>(x.state);
        const bool readable = (was & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;  // (a read state with the copy in it)
        if (!readable)
            transition(l, x.game, was, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(l, x.ours, mine, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(l, x.ours, 0, 0, x.game, x.base[0], x.base[1], rw, rh);
        transition(l, x.ours, D3D12_RESOURCE_STATE_COPY_DEST, mine);
        if (!readable)
            transition(l, x.game, D3D12_RESOURCE_STATE_COPY_SOURCE, was);
        b->Set(x.key, x.ours);
        b->Set(x.bx, 0u);
        b->Set(x.by, 0u);
    }
    if (o) {
        b->Set(NVSDK_NGX_Parameter_Output, o);
        b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u);
        b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);
    }
    const NVSDK_NGX_Result r = evaluateOriginal(l, use, b, callback);
    if (o) {
        transition(l, o, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const auto was = static_cast<D3D12_RESOURCE_STATES>(st[3]);
        if (was != D3D12_RESOURCE_STATE_COPY_DEST)
            transition(l, e.output, was, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(l, e.output, e.outputBase[0], e.outputBase[1], o, 0, 0, ow, oh);
        if (was != D3D12_RESOURCE_STATE_COPY_DEST)
            transition(l, e.output, D3D12_RESOURCE_STATE_COPY_DEST, was);
        transition(l, o, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        b->Set(NVSDK_NGX_Parameter_Output, e.output);
        b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, e.outputBase[0]);
        b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, e.outputBase[1]);
    }
    for (const auto& x : in) {
        if (!x.ours)
            continue;
        b->Set(x.key, x.game);
        b->Set(x.bx, x.base[0]);
        b->Set(x.by, x.base[1]);
    }
    return r;
}

}  // namespace focus_ngx_impl

void set_eye_live(uint64_t packed) { eyeLiveState.store(packed, std::memory_order_relaxed); }
void set_eye_live_out(uint64_t packed) { eyeLiveOut.store(packed, std::memory_order_relaxed); }

}  // namespace simqvfr::focus_ngx

#endif
