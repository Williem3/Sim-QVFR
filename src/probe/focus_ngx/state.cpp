// The NGX focus DLSS (src/probe/focus_ngx/): the state its parts share, and the small helpers they all use.

#include "state.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cwctype>
#include <string>
#include <vector>

#include "../../engine/ngx_common.h"

#if defined(SIM_QVFR_NGX)

namespace simqvfr::focus_ngx {

namespace focus_ngx_impl {

CreateFn createOriginal = nullptr;
EvaluateFn evaluateOriginal = nullptr;
AllocateFn allocateFn = nullptr;
DestroyFn destroyFn = nullptr;
ReleaseFn releaseFn = nullptr;
// NGX's lifetime as the game runs it. A shutdown (the game's, on a change of its upscaling settings) frees every
// feature and parameter bag made on it, ours too: our handles from before are dead and must not be released or
// evaluated again (06:23 run: NVSDK_NGX_D3D12_ReleaseFeature read a freed handle, an access violation, 60 ms after a
// DLAA -> Performance change). `generation` counts the shutdowns; lifeLock is held shared around our own NGX calls.
SRWLOCK lifeLock = SRWLOCK_INIT;
std::atomic<uint64_t> generation{1};
// This thread's shared hold on lifeLock: SRW locks don't nest (a second shared acquire behind a waiting shutdown
// deadlocks), so only the outermost scope takes it; a shutdown reached under it can't wait for exclusive either.
thread_local int lifeDepth = 0;
void life_enter() {
    if (lifeDepth++ == 0)
        AcquireSRWLockShared(&lifeLock);
}
void life_leave() {
    if (--lifeDepth == 0)
        ReleaseSRWLockShared(&lifeLock);
}
std::atomic<int> releasesLogged{0}, staleLogged{0};
std::atomic<bool> hooked{false};
SRWLOCK lock = SRWLOCK_INIT;
std::atomic<uint64_t> evaluations{0};
std::atomic<int> eyePreset{0}, focusPreset{0};  // set_presets: 0 the game's own
std::atomic<bool> eyeRemake{false};             // set_options: a live eye preset remakes the game's feature
// The right eye evaluated from inputs of its own at x 0 (copies of its half of ACE's double-wide colour, motion, depth
// and bias mask, and an output of ours copied back): NGX's preset K smears the right eye when it reads it at x past 0
// of ACE's double-wide targets (F didn't).
std::atomic<bool> rightOwnInputs{false};
// Frame generation's copies (set_framegen_copies), paused the same way (from a release or shutdown to the next feature).
std::atomic<bool> fgCopies{false}, fgPaused{false};
Watch watched[kWatchEye1 + 5];
std::atomic<bool> watchOn{false};
// The state `r` was last transitioned to (watching it from now on if it wasn't); -1 not known yet.
int watched_state(int slot, ID3D12Resource* r) {
    Watch& w = watched[slot];
    if (w.r.load() != r) {
        w.state.store(-1);
        w.r.store(r);
        watchOn.store(true);
        return -1;
    }
    return w.state.load();
}

bool same_desc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    // (field by field: the struct has padding after Dimension, which GetDesc leaves undefined)
    return a.Dimension == b.Dimension && a.Alignment == b.Alignment && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality &&
           a.Layout == b.Layout && a.Flags == b.Flags;
}
void transition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    l->ResourceBarrier(1, &x);
}
void copy_region(ID3D12GraphicsCommandList* l, ID3D12Resource* to, unsigned tx, unsigned ty, ID3D12Resource* from,
                 unsigned fx, unsigned fy, unsigned w, unsigned h) {
    D3D12_TEXTURE_COPY_LOCATION dst{to, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = src.SubresourceIndex = 0;
    const D3D12_BOX box{fx, fy, 0, fx + w, fy + h, 1};
    l->CopyTextureRegion(&dst, tx, ty, 0, &src, &box);
}
std::atomic<bool> forcedDlaa{false}, focusRunning{false};
std::vector<GameFeature> gameFeatures;
std::atomic<uint64_t> eyeLiveState{0};  // set_eye_live
std::vector<OldFeature> oldFeatures;  // under `lock`

const char* const kPresetKeys[6] = {
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality};

bool ok(NVSDK_NGX_Result r) { return ngx_succeeded(static_cast<unsigned>(r)); }

std::string name_of(ID3D12Resource* r) {
    if (!r)
        return "-";
    wchar_t name[96] = {};
    UINT size = sizeof(name) - sizeof(wchar_t);
    if (FAILED(r->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name)) || !name[0])
        return "unnamed";
    std::string out;
    for (const wchar_t* c = name; *c; ++c)
        out += (std::iswalnum(*c) || *c == L'_' || *c == L'.') ? static_cast<char>(*c) : '_';
    return out;
}

unsigned get_ui(const Bag* b, const char* k) {
    unsigned v = 0;
    return ok(b->Get(k, &v)) ? v : 0;
}
int get_i(const Bag* b, const char* k, bool* has) {
    int v = 0;
    const bool h = ok(b->Get(k, &v));
    if (has)
        *has = h;
    return h ? v : 0;
}
float get_f(const Bag* b, const char* k, bool* has) {
    float v = 0;
    const bool h = ok(b->Get(k, &v));
    if (has)
        *has = h;
    return h ? v : 0;
}
OptimalFn optimalOriginal = nullptr;

}  // namespace focus_ngx_impl

}  // namespace simqvfr::focus_ngx

#endif
