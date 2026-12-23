#include "focus_ngx.h"

#include <windows.h>
#include <dxgi1_4.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cwctype>
#include <mutex>
#include <algorithm>
#include <utility>
#include <string>
#include <vector>


#include "../engine/code_patch.h"
#include "../engine/d3d12_multiview_logic.h"
#include "../engine/ngx_common.h"
#include "../log.h"
#include "framegen_copy.h"

#if defined(SIM_QVFR_NGX)
#include <nvsdk_ngx_params.h>
#endif

namespace simqvfr::focus_ngx {

// ---- one budget for every NGX feature of ours in this process (ngx_budget.h) ----
namespace {
std::mutex budgetLock;
CreationBudget budget;
BudgetRules budgetRules;
BudgetWait budgetSaid = BudgetWait::kNone;
const char* use_name(BudgetUse use) {
    return use == BudgetUse::kMode ? "a focus mode" : use == BudgetUse::kSize ? "a focus size" : "other";
}
void expire_holds(uint64_t now) {  // (budgetLock held)
    for (int u = 0; u < kBudgetHolders; ++u) {
        const BudgetHold h = budget.holds[u];
        if (!h.n || now < h.atMs + budgetRules.holdMs) continue;
        budget.holds[u] = {};
        logf("focus dlss: budget: %u creation(s) kept for %s given back: not used in %llu ms (%u still kept in all)",
             h.n, use_name(static_cast<BudgetUse>(u)), static_cast<unsigned long long>(budgetRules.holdMs),
             budget.held());
    }
}
void say_wait(BudgetWait w, unsigned n, const char* who, uint64_t now) {  // (budgetLock held)
    if (budgetSaid == w) return;
    budgetSaid = w;
    logf(
        "focus dlss: budget: %u creation(s) for %s wait: %u made this minute (of %u, the last %u kept for a focus "
        "mode), %u this session (of %u), %u kept for decisions: %s (one budget for every NGX feature of ours in this "
        "process; what runs stays drawn)",
        n, who ? who : "?", budget.this_minute(now), budgetRules.perMinute, budgetRules.modeRoom, budget.made,
        budgetRules.perSession, budget.held(),
        w == BudgetWait::kMinute ? "until the minute frees one" : "until the next launch");
}
}  // namespace
bool creation_budget(unsigned n, const char* who, bool charge, BudgetWait* wait, bool dlaa, bool focus) {
    std::lock_guard<std::mutex> hold(budgetLock);
    const uint64_t now = GetTickCount64();
    expire_holds(now);
    // A focus view's feature uses a creation a decision kept (no new look at the room: the decision had it).
    if (focus && n == 1 && budget.held()) {
        if (wait) *wait = BudgetWait::kNone;
        if (charge) budget.use_hold(now), budgetSaid = BudgetWait::kNone;
        return true;
    }
    uint64_t freeAt = 0;
    const BudgetWait w = budget.room_for(n, now, BudgetUse::kOther, budgetRules, &freeAt, dlaa);
    if (wait) *wait = w;
    if (w == BudgetWait::kNone) {
        if (charge) budget.charge(n, now);
        if (charge) budgetSaid = BudgetWait::kNone;
        return true;
    }
    say_wait(w, n, who, now);
    (void)freeAt;
    return false;
}
bool creation_reserve(BudgetUse use, unsigned n, const char* who, BudgetWait* wait, bool dlaa) {
    std::lock_guard<std::mutex> hold(budgetLock);
    const uint64_t now = GetTickCount64();
    expire_holds(now);
    const uint32_t had = budget.holds[static_cast<int>(use)].n;
    const BudgetWait w = budget.reserve(use, n, now, budgetRules, nullptr, dlaa);
    if (wait) *wait = w;
    if (w != BudgetWait::kNone) {
        if (had)
            logf("focus dlss: budget: %u creation(s) kept for %s given back: superseded by a decision that waits", had,
                 use_name(use));
        say_wait(w, n, who, now);
        return false;
    }
    budgetSaid = BudgetWait::kNone;
    if (n)
        logf(
            "focus dlss: budget: %u creation(s) kept for %s (%s%u given back): %u made this minute (of %u), %u this "
            "session (of %u), %u kept in all",
            n, who ? who : use_name(use), had ? "replacing its earlier ones, " : "", had, budget.this_minute(now),
            budgetRules.perMinute, budget.made, budgetRules.perSession, budget.held());
    else if (had)
        logf("focus dlss: budget: %u creation(s) kept for %s given back: its decision needs none", had, use_name(use));
    return true;
}
void creation_give_back(BudgetUse use, const char* why) {
    std::lock_guard<std::mutex> hold(budgetLock);
    if (const uint32_t n = budget.give_back(use))
        logf("focus dlss: budget: %u creation(s) kept for %s given back: %s (%u still kept in all)", n, use_name(use),
             why ? why : "?", budget.held());
}
BudgetState budget_state() {
    std::lock_guard<std::mutex> hold(budgetLock);
    BudgetState s;
    s.made = budget.made;
    s.thisMinute = budget.this_minute(GetTickCount64());
    s.rules = budgetRules;
    s.held = budget.held();
    return s;
}
void budget_reset_for_tests(const BudgetRules& rules) {
    std::lock_guard<std::mutex> hold(budgetLock);
    budget = {};
    budgetRules = rules;
    budgetSaid = BudgetWait::kNone;
}
bool video_memory(ID3D12Device* device, uint64_t& usage, uint64_t& budgetBytes) {
    usage = budgetBytes = 0;
    if (!device) return false;
    static std::mutex cacheLock;
    static LUID cachedLuid{};
    static IDXGIAdapter3* cached = nullptr;  // (kept for the process: one adapter)
    const LUID luid = device->GetAdapterLuid();
    std::lock_guard<std::mutex> hold(cacheLock);
    if (!cached || cachedLuid.LowPart != luid.LowPart || cachedLuid.HighPart != luid.HighPart) {
        IDXGIFactory4* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory))) || !factory)
            return false;
        IDXGIAdapter3* adapter = nullptr;
        const HRESULT hr =
            factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter));
        factory->Release();
        if (FAILED(hr) || !adapter) return false;
        if (cached) cached->Release();
        cached = adapter;
        cachedLuid = luid;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO m{};
    if (FAILED(cached->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m))) return false;
    usage = m.CurrentUsage;
    budgetBytes = m.Budget;
    return true;
}

#if !defined(SIM_QVFR_NGX)

// Built without NVIDIA's NGX headers: no focus DLSS.
void forbid() {}
bool forbidden() {
    return true;
}
bool install() { return false; }
bool installed() { return false; }
bool inside_evaluation() {
    return false;
}
void preload() {}
void set_presets(int, int) {}
int focus_preset() { return 0; }
void set_options(float, bool, bool) {}
float jitter_x() { return 1; }
State state() { return {}; }
void note_focus_running(bool) {}
bool latest(int, EyeEval&) { return false; }
CreateInfo create_info() { return {}; }
uint64_t game_evaluations() { return 0; }
struct Feature {};
Feature* make(ID3D12GraphicsCommandList*, unsigned, unsigned, int, unsigned, unsigned, bool*) {
    return nullptr;
}
uint64_t feature_bytes(const Feature*) {
    return 0;
}
void release(Feature*) {}
bool optimal_query(Feature*, unsigned, unsigned, int, OptimalAnswer&) {
    return false;
}
bool alive(const Feature*) { return false; }
uint64_t lifetime() { return 0; }
bool in_lifetime(uint64_t life, const std::function<void()>& run) {
    if (life)
        return false;
    run();
    return true;
}
void set_eye_live(uint64_t) {}
void set_framegen_copies(bool) {}
void set_framegen_glass(bool) {}
void set_framegen_opaque(ID3D12Resource*) {}
bool framegen_copy(int, FramegenCopy&) { return false; }
bool framegen_running() { return false; }
uint64_t framegen_copies_made() { return 0; }
void framegen_focus_after(ID3D12GraphicsCommandList*, const FocusSource&) {}
uint64_t framegen_focus_copies_made() { return 0; }
void set_right_own_inputs(bool) {}
bool right_own_inputs() { return false; }
bool watching() { return false; }
void note_transition(ID3D12Resource*, D3D12_RESOURCE_STATES) {}
void set_eye_live_out(uint64_t) {}
void set_live_region(LiveRegionOf) {}
LiveDlssStats live_dlss_stats() {
    return {};
}
void set_release_observer(ReleaseObserver) {}
void set_after_evaluation(AfterEvaluation) {}
bool evaluate(ID3D12GraphicsCommandList*, Feature*, const Inputs&) { return false; }

#else

namespace {

using Bag = NVSDK_NGX_Parameter;
using CreateFn = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, Bag*, NVSDK_NGX_Handle**);
using EvaluateFn = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const Bag*, void*);
using AllocateFn = NVSDK_NGX_Result (*)(Bag**);
using DestroyFn = NVSDK_NGX_Result (*)(Bag*);
using ReleaseFn = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);

CreateFn createOriginal = nullptr;
EvaluateFn evaluateOriginal = nullptr;
AllocateFn allocateFn = nullptr;
DestroyFn destroyFn = nullptr;
ReleaseFn releaseFn = nullptr;
// NGX's lifetime as the game runs it. A shutdown (the game's, on a change of its upscaling settings) frees every
// feature and parameter bag made on it, ours too: our handles from before are dead and must not be released or
// evaluated again (06:23 run: NVSDK_NGX_D3D12_ReleaseFeature read a freed handle, an access violation, 60 ms after a
// DLAA -> Performance change). `generation` counts the shutdowns; lifeLock is held shared around our own NGX calls.
using ShutdownFn = NVSDK_NGX_Result (*)();
using Shutdown1Fn = NVSDK_NGX_Result (*)(ID3D12Device*);
ShutdownFn shutdownOriginal = nullptr;
Shutdown1Fn shutdown1Original = nullptr;
ReleaseFn releaseOriginal = nullptr;  // the game's releases, seen
SRWLOCK lifeLock = SRWLOCK_INIT;
std::atomic<uint64_t> generation{1};
std::atomic<ReleaseObserver> releaseObserver{nullptr};
std::atomic<AfterEvaluation> afterEvaluation{nullptr};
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
struct LifeShared {
    LifeShared() { life_enter(); }
    ~LifeShared() { life_leave(); }
    LifeShared(const LifeShared&) = delete;
    LifeShared& operator=(const LifeShared&) = delete;
};
std::atomic<int> releasesLogged{0}, staleLogged{0};
std::atomic<bool> hooked{false};
bool tried = false;
SRWLOCK lock = SRWLOCK_INIT;
CreateInfo made;
EyeEval eyes[2];
std::atomic<uint64_t> evaluations{0};
// Detailed logs: each game feature's evaluations traced (its first three, then every 900th), by handle.
std::vector<std::pair<const NVSDK_NGX_Handle*, uint64_t>> traced;
bool trace_due(const NVSDK_NGX_Handle* h) {
    if (!log_debug())
        return false;
    AcquireSRWLockExclusive(&lock);
    auto at = std::find_if(traced.begin(), traced.end(), [&](const auto& t) { return t.first == h; });
    if (at == traced.end()) {
        if (traced.size() >= 16)
            traced.erase(traced.begin());
        traced.push_back({h, 0});
        at = traced.end() - 1;
    }
    const uint64_t n = at->second++;
    ReleaseSRWLockExclusive(&lock);
    return n < 3 || n % 900 == 0;
}
std::atomic<int> eyePreset{0}, focusPreset{0};  // set_presets: 0 the game's own
std::atomic<bool> eyeRemake{false};             // set_options: a live eye preset remakes the game's feature
std::atomic<float> jitterX{1.0f};        // set_options
// The right eye evaluated from inputs of its own at x 0 (copies of its half of ACE's double-wide colour, motion, depth
// and bias mask, and an output of ours copied back): NGX's preset K smears the right eye when it reads it at x past 0
// of ACE's double-wide targets (F didn't).
std::atomic<bool> rightOwnInputs{false};
// From a release of the game's (its settings menu, a rebuild) to its next DLSS feature: the right eye as the game gave it.
std::atomic<bool> ownPaused{false};
// Frame generation's copies (set_framegen_copies), paused the same way (from a release or shutdown to the next feature).
std::atomic<bool> fgCopies{false}, fgPaused{false};
struct OwnCopy {
    ID3D12Resource* from = nullptr;  // the game's resource it was made for (by pointer and description)
    D3D12_RESOURCE_DESC fromDesc{};
    unsigned w = 0, h = 0;
    ID3D12Resource* ours = nullptr;  // (a reference held)
};
OwnCopy ownCopies[5];  // colour, motion, depth, output, bias mask; under `lock`
std::atomic<int> ownLogged{0};
// The states the game left them in (note_transition): colour, motion, depth, output, bias mask, and (5) the opaque
// scene before its translucent layers (set_framegen_opaque). -1: no transition seen.
struct Watch {
    std::atomic<ID3D12Resource*> r{nullptr};
    std::atomic<int> state{-1};
};
// ACE 0.9 hands DLSS one double-wide texture for both eyes, 0.10 textures of each eye's own (dlss_velocity_view0 / _view1
// and the like): with one slot for both, each eye's evaluation put the other's state back to -1, and frame generation never
// copied an eye's vectors. So eye 1's colour, motion, depth, output and bias mask have slots of their own (6-10).
constexpr int kWatchOpaque = 5, kWatchEye1 = 6;
Watch watched[kWatchEye1 + 5];
constexpr int eye_watch(int eye, int slot) { return eye == 1 ? kWatchEye1 + slot : slot; }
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

std::string name_of(ID3D12Resource* r);
// Ours replaced: released this many evaluations later (the GPU may still be copying into or out of them).
struct OldCopy {
    ID3D12Resource* ours;
    uint64_t due;
};
std::vector<OldCopy> oldCopies;  // under `lock`
std::atomic<int> copiesMade{0};
// The churn guard's count: textures made within kChurnWindow evaluations of the one before (a live periphery change
// remakes a few at once, which is not churn; remade every few frames is).
std::atomic<int> copiesChurn{0};
std::atomic<uint64_t> lastCopyAt{0};
constexpr uint64_t kChurnWindow = 600;
bool same_desc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    // (field by field: the struct has padding after Dimension, which GetDesc leaves undefined)
    return a.Dimension == b.Dimension && a.Alignment == b.Alignment && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality &&
           a.Layout == b.Layout && a.Flags == b.Flags;
}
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

void transition(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    l->ResourceBarrier(1, &x);
}
// Subresource 0's alone (a texture with mips whose other mips may rest in other states: ACE's opaqueSceneBlur).
void transition0(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = {r, 0, a, b};
    l->ResourceBarrier(1, &x);
}
void copy_region(ID3D12GraphicsCommandList* l, ID3D12Resource* to, unsigned tx, unsigned ty, ID3D12Resource* from,
                 unsigned fx, unsigned fy, unsigned w, unsigned h) {
    D3D12_TEXTURE_COPY_LOCATION dst{to, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = src.SubresourceIndex = 0;
    const D3D12_BOX box{fx, fy, 0, fx + w, fy + h, 1};
    l->CopyTextureRegion(&dst, tx, ty, 0, &src, &box);
}
std::atomic<bool> peripheryDlaa{false};  // set_options
std::atomic<bool> forcedDlaa{false}, focusRunning{false};
using OptimalFn = NVSDK_NGX_Result (*)(Bag*);
using ParametersFn = NVSDK_NGX_Result (*)(Bag**);
OptimalFn optimalOriginal = nullptr;
ParametersFn capabilityOriginal = nullptr;
std::atomic<bool> optimalHooked{false};
std::atomic<int> optimalLogged{0};

// The game's own SuperSampling features (its eyes), as made: what a replacement with another preset needs.
struct GameFeature {
    const NVSDK_NGX_Handle* game = nullptr;
    CreateInfo info;            // as the game asked
    int quality = 0;            // as made (DLAA when forced)
    unsigned creationMask = 1, visibilityMask = 1;
    int subrects = 0;
    bool hasSubrects = false;
    int preset = 0;             // the preset override it runs with now (0: the game's own)
    NVSDK_NGX_Handle* ours = nullptr;  // our replacement (null: the game's own feature runs)
    int basePreset = 0;         // the override the game's own feature was made with
    // the live periphery: our feature at the size the eye is drawn now
    NVSDK_NGX_Handle* live = nullptr;
    unsigned liveW = 0, liveH = 0, liveOutW = 0, liveOutH = 0;
    int livePreset = 0;
};
std::vector<GameFeature> gameFeatures;
std::atomic<uint64_t> eyeLiveState{0};  // set_eye_live
std::atomic<uint64_t> eyeLiveOut{0};    // set_eye_live_out
// Live eyes with the game's own DLSS (set_live_region): each eye's last evaluated region, and the counts.
std::atomic<LiveRegionOf> liveRegionOf{nullptr};
SRWLOCK liveSeenLock = SRWLOCK_INIT;
live_dlss::EyeSeen liveSeen[2];  // (under liveSeenLock)
std::atomic<uint64_t> liveEvals{0}, liveLive{0}, liveCorrected{0}, liveResets{0}, liveMvUv{0}, liveMvUnknown{0};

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
// Features of ours that were replaced: released a few evaluations later (the GPU may still be running their last one).
struct OldFeature {
    NVSDK_NGX_Handle* handle;
    uint64_t generation, due;
};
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

std::string describe(ID3D12Resource* r) {
    if (!r)
        return "-";
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s %llux%u fmt %d x%u", name_of(r).c_str(), static_cast<unsigned long long>(d.Width),
                  d.Height, static_cast<int>(d.Format), d.SampleDesc.Count);
    return buf;
}

ID3D12Resource* get_res(const Bag* b, const char* k) {
    ID3D12Resource* r = nullptr;
    return ok(b->Get(k, &r)) ? r : nullptr;
}
unsigned get_ui(const Bag* b, const char* k) {
    unsigned v = 0;
    return ok(b->Get(k, &v)) ? v : 0;
}
int get_i(const Bag* b, const char* k, bool* has = nullptr) {
    int v = 0;
    const bool h = ok(b->Get(k, &v));
    if (has)
        *has = h;
    return h ? v : 0;
}
float get_f(const Bag* b, const char* k, bool* has = nullptr) {
    float v = 0;
    const bool h = ok(b->Get(k, &v));
    if (has)
        *has = h;
    return h ? v : 0;
}

// NGX's DLSS optimal-settings query (the callback a parameter bag hands out): the game asks it for its render size in
// the chosen mode. With peripheryDlaa the answer is render = output for every mode, so the game draws its eyes at full
// size and its feature (made as DLAA in createHook) only antialiases.
NVSDK_NGX_Result optimalHook(Bag* p) {
    const NVSDK_NGX_Result r = optimalOriginal(p);
    if (!p || !ok(r))
        return r;
    const unsigned w = get_ui(p, NVSDK_NGX_Parameter_Width), h = get_ui(p, NVSDK_NGX_Parameter_Height);
    const unsigned ow = get_ui(p, NVSDK_NGX_Parameter_OutWidth), oh = get_ui(p, NVSDK_NGX_Parameter_OutHeight);
    const int quality = get_i(p, NVSDK_NGX_Parameter_PerfQualityValue);
    const bool force = peripheryDlaa.load() && w && h && ow && oh && (ow != w || oh != h);
    if (optimalLogged.fetch_add(1) < 12)
        logf("focus dlss: the game asked NGX's optimal settings: target %ux%u, quality %d -> render %ux%u%s", w, h, quality,
             ow, oh, force ? "; answered render = target (periphery DLAA)" : "");
    if (force) {
        p->Set(NVSDK_NGX_Parameter_OutWidth, w);
        p->Set(NVSDK_NGX_Parameter_OutHeight, h);
        p->Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, w);
        p->Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, h);
        p->Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, w);
        p->Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, h);
    }
    return r;
}

// A parameter bag NGX hands the game: the optimal-settings callback it carries, detoured once.
void hook_optimal(Bag* bag) {
    if (!bag || optimalHooked.load())
        return;
    void* callback = nullptr;
    if (!ok(bag->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback)) || !callback)
        return;
    if (optimalHooked.exchange(true))
        return;
    int s = hook_create(callback, reinterpret_cast<void*>(&optimalHook), reinterpret_cast<void**>(&optimalOriginal));
    if (s == kHookOk)
        s = hook_enable(callback);
    logf("focus dlss: NGX's DLSS optimal-settings query %s", s == kHookOk ? "detoured" : hook_status_name(s));
}

NVSDK_NGX_Result capabilityHook(Bag** out) {
    const NVSDK_NGX_Result r = capabilityOriginal(out);
    if (ok(r) && out)
        hook_optimal(*out);
    return r;
}

NVSDK_NGX_Result allocateHook(Bag** out) {
    const NVSDK_NGX_Result r = allocateFn(out);
    if (ok(r) && out)
        hook_optimal(*out);
    return r;
}

NVSDK_NGX_Result createHook(ID3D12GraphicsCommandList* l, NVSDK_NGX_Feature feature, Bag* bag, NVSDK_NGX_Handle** out) {
    if (feature == NVSDK_NGX_Feature_SuperSampling && bag) {
        if (ownPaused.exchange(false))
            log_line("focus dlss: the right eye's own inputs resume (the game makes its DLSS again)");
        if (fgCopies.load() && fgPaused.exchange(false))
            log_line("ace framegen: copies resume (the game makes its DLSS again)");
        CreateInfo c;
        c.seen = true;
        c.width = get_ui(bag, NVSDK_NGX_Parameter_Width);
        c.height = get_ui(bag, NVSDK_NGX_Parameter_Height);
        c.outWidth = get_ui(bag, NVSDK_NGX_Parameter_OutWidth);
        c.outHeight = get_ui(bag, NVSDK_NGX_Parameter_OutHeight);
        c.quality = get_i(bag, NVSDK_NGX_Parameter_PerfQualityValue);
        c.flags = get_i(bag, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags);
        for (int i = 0; i < 6; ++i) {
            unsigned v = 0;
            c.presetSet[i] = ok(bag->Get(kPresetKeys[i], &v));
            c.presets[i] = v;
        }
        AcquireSRWLockExclusive(&lock);
        made = c;
        ReleaseSRWLockExclusive(&lock);
        logf("focus dlss: the game made a DLSS feature: render %ux%u, output %ux%u, quality %d, create flags 0x%x, "
             "presets DLAA %u Q %u B %u P %u UP %u UQ %u",
             c.width, c.height, c.outWidth, c.outHeight, c.quality, c.flags, c.presets[0], c.presets[1], c.presets[2],
             c.presets[3], c.presets[4], c.presets[5]);
        {  // What the game tells NGX about its inputs (frame generation reads the same vectors and depth).
            const unsigned f = static_cast<unsigned>(c.flags);
            logf("focus dlss: the game's create flags 0x%x: IsHDR %d, MVLowRes %d (vectors at the render size), "
                 "MVJittered %d (%s), DepthInverted %d (1 near), DoSharpening %d, AutoExposure %d, AlphaUpscaling %d",
                 f, (f & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) ? 1 : 0, (f & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) ? 1 : 0,
                 (f & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) ? 1 : 0,
                 (f & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) ? "the vectors carry the jitter"
                                                               : "the vectors without the jitter",
                 (f & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) ? 1 : 0, (f & (1u << 5)) ? 1 : 0,
                 (f & NVSDK_NGX_DLSS_Feature_Flags_AutoExposure) ? 1 : 0, (f & (1u << 7)) ? 1 : 0);
        }
        if (c.width != c.outWidth || c.height != c.outHeight)
            logf("focus dlss: the game's mode upscales its eyes (%ux%u -> %ux%u): the periphery is not DLAA in this mode; the "
                 "focus views are drawn from its render-size targets",
                 c.width, c.height, c.outWidth, c.outHeight);
        // The periphery at DLAA in every in-game mode: with the optimal-settings query answered render = output, the
        // game's feature is made as DLAA (`made` keeps the game's own mode).
        forcedDlaa = false;
        if (peripheryDlaa.load() && c.quality != static_cast<int>(NVSDK_NGX_PerfQuality_Value_DLAA)) {
            if (c.width == c.outWidth && c.height == c.outHeight) {
                bag->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(NVSDK_NGX_PerfQuality_Value_DLAA));
                forcedDlaa = true;
                logf("focus dlss: the game's feature (in-game mode %d) made as DLAA: the periphery at %ux%u", c.quality,
                     c.width, c.height);
            } else {
                log_line("focus dlss: periphery DLAA asked, but the game still renders its eyes smaller than its output in "
                         "this mode (its render size does not come from NGX's optimal-settings query)");
            }
        }
        // The eyes' (the periphery's) preset override: the game's feature made with ours for every mode (the one change
        // to the game's NGX calls; `made` keeps the game's own for our focus features).
        if (const int preset = eyePreset.load(); preset > 0) {
            for (const char* key : kPresetKeys)
                bag->Set(key, static_cast<unsigned>(preset));
            logf("focus dlss: the game's feature (the eyes, the periphery) made with preset %d instead of its own", preset);
        }
        GameFeature g;
        g.info = c;
        g.quality = forcedDlaa.load() ? static_cast<int>(NVSDK_NGX_PerfQuality_Value_DLAA) : c.quality;
        if (const unsigned m = get_ui(bag, NVSDK_NGX_Parameter_CreationNodeMask))
            g.creationMask = m;
        if (const unsigned m = get_ui(bag, NVSDK_NGX_Parameter_VisibilityNodeMask))
            g.visibilityMask = m;
        g.subrects = get_i(bag, NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, &g.hasSubrects);
        g.preset = g.basePreset = eyePreset.load();
        const NVSDK_NGX_Result r = createOriginal(l, feature, bag, out);
        if (ok(r) && out && *out) {
            g.game = *out;
            AcquireSRWLockExclusive(&lock);
            std::erase_if(gameFeatures, [&](const GameFeature& f) { return f.game == g.game; });  // a handle's address reused
            if (gameFeatures.size() >= 8)
                gameFeatures.erase(gameFeatures.begin());
            gameFeatures.push_back(g);
            ReleaseSRWLockExclusive(&lock);
        }
        return r;
    }
    return createOriginal(l, feature, bag, out);
}

// The eyes' preset changed while running: a feature of ours like the game's with that preset, recorded into the game's
// list ahead of its evaluation. The game's own feature stays (it releases it itself); an older replacement of ours is
// retired (released a few evaluations later), one per change would leak otherwise.
void retire_feature_later(NVSDK_NGX_Handle* handle);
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

bool guarded_release(NVSDK_NGX_Handle* handle, Bag* bag);

// Under no lock: a replaced feature of ours goes once `evaluations` has passed its due count.
void retire_feature_later(NVSDK_NGX_Handle* handle) {
    if (!handle)
        return;
    AcquireSRWLockExclusive(&lock);
    oldFeatures.push_back({handle, generation.load(), evaluations.load() + 16});
    ReleaseSRWLockExclusive(&lock);
}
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
                              void* callback, unsigned outW = 0, unsigned outH = 0) {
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

// Frame generation's copies of an eye's vectors and depth (focus_ngx.h FramegenCopy): kFgRing per eye, used in turn.
constexpr int kFgRing = 3;
struct FgSlot {
    ID3D12Resource *motion = nullptr, *depth = nullptr, *reactive = nullptr;  // (a reference held)
    ID3D12Resource *opaque = nullptr, *composed = nullptr;                   // the glass inputs (a reference held)
    D3D12_RESOURCE_DESC motionFrom{}, depthFrom{}, reactiveFrom{};  // the game's textures' descriptions they were made for
    D3D12_RESOURCE_DESC opaqueFrom{}, composedFrom{};
    unsigned w = 0, h = 0;
    FramegenCopy copy;
};
FgSlot fgRing[4][kFgRing];  // views 0-1 the eyes, 2-3 their focus views; under `lock`
int fgNext[4] = {}, fgLatest[4] = {-1, -1, -1, -1};
std::vector<OldCopy> fgOld;  // replaced: released 64 evaluations later (under `lock`)
std::atomic<uint64_t> fgMade{0}, fgFocusMade{0};
std::atomic<int> fgLogged{0}, fgTexturesMade{0}, fgFocusLogged{0};
std::atomic<uint64_t> fgReactiveMade{0};  // eyes copied with the game's bias mask (the reactive mask)
std::atomic<uint64_t> fgGlassMade{0};     // views copied with the glass inputs (FramegenGlass)
std::atomic<bool> fgGlass{false};          // the glass inputs copied at all (set_framegen_glass)
constexpr const char* kGlassNotAsked = "not asked (ace_framegen_mask without glass and framegen_glass_mode 0: the copies "
                                       "skipped)";
ID3D12Resource* fgOpaque = nullptr;       // the game's opaque scene (set_framegen_opaque; a reference held; under `lock`)
// The focus views' depth-stencil depth copied whole first (framegen_copy.h framegen_copy_way); under `lock`.
struct FgStage {
    ID3D12Resource* ours = nullptr;  // (a reference held)
    D3D12_RESOURCE_DESC from{};
    unsigned w = 0, h = 0;
} fgStage;

// Frame generation's copies timed on the game's own list (the 'ace framegen cost' line, ace-framegen-trim1): a timestamp
// before and after each call's copies, resolved on that list into a readback ring, read when its slot comes round again
// (kStampRing calls on: long done on the GPU), summed by kind and logged every kStampLogMs. The layer's 'framegen cost'
// line has the slot's own work (the warp, on the game's queue through D3D11On12).
constexpr UINT kStampRing = 64;  // pairs of timestamps
constexpr ULONGLONG kStampLogMs = 30000;
enum StampKind { kStampNone, kStampEyes, kStampFocus, kStampKinds };
struct FgStamps {
    ID3D12QueryHeap* heap = nullptr;   // (references held for the process)
    ID3D12Resource* readback = nullptr;
    UINT64 frequency = 0;
    bool failed = false;
    int kind[kStampRing] = {};
    UINT next = 0;
    double sumMs[kStampKinds] = {};
    uint64_t count[kStampKinds] = {};
    ULONGLONG since = 0;
} fgStamps;
SRWLOCK fgStampLock = SRWLOCK_INIT;

// The heap, its readback and the queue's timestamp frequency (a direct queue of our own asked once, let go), made at the
// first copy. False: not to be had (logged once; the copies run untimed).
bool stamps_ready(ID3D12GraphicsCommandList* l) {
    FgStamps& s = fgStamps;
    if (s.heap)
        return true;
    if (s.failed)
        return false;
    s.failed = true;
    ID3D12Device* device = nullptr;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&device))) || !device)
        return false;
    D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kStampRing * 2, 0};
    D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kStampRing * 2 * sizeof(UINT64);
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ID3D12CommandQueue* queue = nullptr;
    const bool ok = SUCCEEDED(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&s.heap))) &&
                    SUCCEEDED(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                              nullptr, IID_PPV_ARGS(&s.readback))) &&
                    SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
                    SUCCEEDED(queue->GetTimestampFrequency(&s.frequency)) && s.frequency;
    if (queue)
        queue->Release();
    device->Release();
    if (!ok) {
        if (s.heap)
            s.heap->Release();
        if (s.readback)
            s.readback->Release();
        s.heap = nullptr;
        s.readback = nullptr;
        log_line("ace framegen cost: the copies' timestamps couldn't be made: no 'ace framegen cost' line");
        return false;
    }
    s.failed = false;
    s.since = GetTickCount64();
    return true;
}

// Slot `i`'s pair read back (its timestamps long done) into the sums. Under fgStampLock.
void stamps_take(UINT i) {
    FgStamps& s = fgStamps;
    if (s.kind[i] == kStampNone)
        return;
    const D3D12_RANGE range{i * 2 * sizeof(UINT64), (i * 2 + 2) * sizeof(UINT64)};
    void* p = nullptr;
    if (SUCCEEDED(s.readback->Map(0, &range, &p)) && p) {
        const auto* t = reinterpret_cast<const UINT64*>(static_cast<const std::byte*>(p) + range.Begin);
        if (t[1] >= t[0] && t[0]) {
            s.sumMs[s.kind[i]] += static_cast<double>(t[1] - t[0]) * 1000.0 / static_cast<double>(s.frequency);
            ++s.count[s.kind[i]];
        }
        const D3D12_RANGE none{0, 0};
        s.readback->Unmap(0, &none);
    }
    s.kind[i] = kStampNone;
}

// The line every kStampLogMs. Under fgStampLock.
void stamps_log() {
    FgStamps& s = fgStamps;
    const ULONGLONG now = GetTickCount64();
    if (now - s.since < kStampLogMs || (!s.count[kStampEyes] && !s.count[kStampFocus]))
        return;
    const auto per = [&s](int k) { return s.count[k] ? s.sumMs[k] / static_cast<double>(s.count[k]) : 0.0; };
    logf("ace framegen cost: GPU on the game's own list over the last %.0f s: the eyes' copies after the game's DLSS %.3f "
         "ms a call (%llu calls, one per eye a frame: vectors, depth, the bias mask, the glass inputs when asked), the "
         "focus views' copies after our focus DLSS %.3f ms a call (%llu calls, one a frame: both views' vectors, the "
         "depth-stencil twin whole into a stage then its two halves, the glass inputs when asked): about %.3f ms a real "
         "frame (inside the game's GPU time, not the layer's 'framegen cost')",
         static_cast<double>(now - s.since) / 1000.0, per(kStampEyes), static_cast<unsigned long long>(s.count[kStampEyes]),
         per(kStampFocus), static_cast<unsigned long long>(s.count[kStampFocus]), 2 * per(kStampEyes) + per(kStampFocus));
    for (int k = 0; k < kStampKinds; ++k)
        s.sumMs[k] = 0, s.count[k] = 0;
    s.since = now;
}

// The copies' start on `l` (their kind): the pair's slot, or -1 (not timed).
int stamp_begin(ID3D12GraphicsCommandList* l, StampKind kind) {
    AcquireSRWLockExclusive(&fgStampLock);
    int slot = -1;
    if (stamps_ready(l)) {
        FgStamps& s = fgStamps;
        const UINT i = s.next;
        stamps_take(i);  // its last pair, kStampRing calls ago
        stamps_log();
        l->EndQuery(s.heap, D3D12_QUERY_TYPE_TIMESTAMP, i * 2);
        s.kind[i] = kind;
        s.next = (i + 1) % kStampRing;
        slot = static_cast<int>(i);
    }
    ReleaseSRWLockExclusive(&fgStampLock);
    return slot;
}

// The copies' end on `l`, the pair resolved into the readback.
void stamp_end(ID3D12GraphicsCommandList* l, int slot) {
    if (slot < 0)
        return;
    const UINT i = static_cast<UINT>(slot);
    l->EndQuery(fgStamps.heap, D3D12_QUERY_TYPE_TIMESTAMP, i * 2 + 1);
    l->ResolveQueryData(fgStamps.heap, D3D12_QUERY_TYPE_TIMESTAMP, i * 2, 2, fgStamps.readback, i * 2 * sizeof(UINT64));
}

// The replaced textures whose 64 evaluations have passed, released. Under `lock`.
void fg_release_due(uint64_t now) {
    for (size_t i = 0; i < fgOld.size();)
        if (now >= fgOld[i].due) {
            fgOld[i].ours->Release();
            fgOld[i] = fgOld.back();
            fgOld.pop_back();
        } else {
            ++i;
        }
}

// Ours for the game's `from` at w x h (made again when that changes; the one before retired). Under `lock`. Its format
// framegen_copy_format's (a typeless source as the plain format), or with `sourceFormat` the source's own (a stage).
ID3D12Resource* fg_texture(ID3D12Resource*& ours, D3D12_RESOURCE_DESC& madeFor, ID3D12Resource* from, unsigned w, unsigned h,
                           unsigned& slotW, unsigned& slotH, bool sourceFormat = false) {
    const D3D12_RESOURCE_DESC d = from->GetDesc();
    if (ours && slotW == w && slotH == h && same_desc(madeFor, d))
        return ours;
    if (ours)
        fgOld.push_back({ours, evaluations.load() + 64});
    ours = nullptr;
    ID3D12Device* device = nullptr;
    if (FAILED(from->GetDevice(IID_PPV_ARGS(&device))) || !device)
        return nullptr;
    D3D12_RESOURCE_DESC mine = d;
    mine.Width = w;
    mine.Height = h;
    mine.MipLevels = 1;
    mine.DepthOrArraySize = 1;
    if (!sourceFormat && framegen_copy_format(d.Format) != DXGI_FORMAT_UNKNOWN)
        mine.Format = framegen_copy_format(d.Format);
    mine.Flags = d.Flags & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    mine.Alignment = 0;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &mine, kFramegenState, nullptr,
                                                       IID_PPV_ARGS(&ours));
    device->Release();
    if (FAILED(hr)) {
        ours = nullptr;
        logf("ace framegen: a texture of ours for %s %ux%u couldn't be made (0x%08x)", name_of(from).c_str(), w, h,
             static_cast<unsigned>(hr));
        return nullptr;
    }
    madeFor = d;
    const int n = fgTexturesMade.fetch_add(1) + 1;
    if (n <= 12 || n % 100 == 0)
        logf("ace framegen: texture made for %s %ux%u (format %d; %d so far)", name_of(from).c_str(), w, h,
             static_cast<int>(d.Format), n);
    return ours;
}

// After the game's DLSS evaluation `e` of eye `eye`, on its list `l`: its vectors and depth copied into the eye's next
// slot of ours (the region the eye is drawn in), the game's textures put back in the states it left them in.
void framegen_after(ID3D12GraphicsCommandList* l, const EyeEval& e, int eye) {
    if (!fgCopies.load(std::memory_order_relaxed) || fgPaused.load(std::memory_order_relaxed) || !l || !e.motion ||
        eye < 0 || eye > 1)
        return;
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            logf("ace framegen: the game's DLSS evaluation on a list of type %d (not direct): no copies for frame "
                 "generation", static_cast<int>(l->GetType()));
        return;
    }
    // The region the eye is drawn in: its render size, or with the live periphery its top-left part (as NGX was given).
    unsigned w = e.renderW, h = e.renderH, mb[2] = {e.motionBase[0], e.motionBase[1]}, db[2] = {e.depthBase[0], e.depthBase[1]};
    if (const uint64_t live = eyeLiveState.load(std::memory_order_relaxed)) {
        const double fx = static_cast<double>(live & 0xffff) / static_cast<double>((live >> 32) & 0xffff);
        const double fy = static_cast<double>((live >> 16) & 0xffff) / static_cast<double>(live >> 48);
        const auto X = [fx](unsigned v) { return static_cast<unsigned>(std::lround(v * fx)); };
        const auto Y = [fy](unsigned v) { return static_cast<unsigned>(std::lround(v * fy)); };
        w = X(w), h = Y(h), mb[0] = X(mb[0]), mb[1] = Y(mb[1]), db[0] = X(db[0]), db[1] = Y(db[1]);
    }
    if (!w || !h)
        return;
    const D3D12_RESOURCE_DESC md = e.motion->GetDesc();
    const bool depthOk = e.depth && e.depth->GetDesc().SampleDesc.Count == 1 &&
                         !(e.depth->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (md.SampleDesc.Count != 1)
        return;
    // The states the game left its textures in (its last transitions): not assumed; skipped until seen.
    const int ms = watched_state(eye_watch(eye, 1), e.motion);
    const int ds = depthOk ? watched_state(eye_watch(eye, 2), e.depth) : 0;
    if (ms < 0 || ds < 0) {
        static std::atomic<int> waited{0};
        const int waits = waited.fetch_add(1);
        if (waits < 2)
            log_line("ace framegen: waiting for the game's transitions of its vectors and depth (states not seen yet)");
        else if (waits == 1800)
            logf("ace framegen: still waiting after %d evaluations: eye %d's vectors %s state %d, depth %s state %d (-1: no "
                 "transition of it seen): no copies, so frame generation shows frame N again",
                 waits, eye, e.motionName.c_str(), ms, e.depthName.c_str(), ds);
        return;
    }
    // The reactive mask: the game's bias mask (NGX's "bias current colour"), its eye's part as the vectors' (the same
    // region, from its own base), single-sample, a format the warp reads, its state seen. Else none this frame (why kept).
    const char* reactiveWhy = "";
    unsigned rb[2] = {e.biasBase[0], e.biasBase[1]};
    D3D12_RESOURCE_DESC bd{};
    int bs = -1;
    if (!e.bias) {
        reactiveWhy = "the game's evaluation has no bias mask";
    } else {
        bd = e.bias->GetDesc();
        if (const uint64_t live = eyeLiveState.load(std::memory_order_relaxed)) {  // the live periphery's region
            const double fx = static_cast<double>(live & 0xffff) / static_cast<double>((live >> 32) & 0xffff);
            const double fy = static_cast<double>((live >> 16) & 0xffff) / static_cast<double>(live >> 48);
            rb[0] = static_cast<unsigned>(std::lround(rb[0] * fx));
            rb[1] = static_cast<unsigned>(std::lround(rb[1] * fy));
        }
        if (framegen_copy_way((bd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0, bd.SampleDesc.Count, bd.Format) !=
            FramegenCopyWay::direct)
            reactiveWhy = "the bias mask can't be copied in part (multisampled, depth-stencil or a format not read)";
        else if (rb[0] + w > bd.Width || rb[1] + h > bd.Height)
            reactiveWhy = "the eye's region is past the bias mask";
        else if ((bs = watched_state(eye_watch(eye, 4), e.bias)) < 0)
            reactiveWhy = "the bias mask's state not seen yet";
    }
    // The glass inputs (FramegenGlass): the opaque scene (the game's refraction source, mip 0) and the colour the game's
    // DLSS is given, the eye's region of each (the colour's base; the opaque scene's the same where it is as large).
    const char* glassWhy = "";
    unsigned gb[2] = {e.colorBase[0], e.colorBase[1]};
    double liveFx = 1;  // the live periphery's share of the eye's width (1: off)
    if (const uint64_t live = eyeLiveState.load(std::memory_order_relaxed)) {  // the live periphery's region
        const double fx = static_cast<double>(live & 0xffff) / static_cast<double>((live >> 32) & 0xffff);
        const double fy = static_cast<double>((live >> 16) & 0xffff) / static_cast<double>(live >> 48);
        gb[0] = static_cast<unsigned>(std::lround(gb[0] * fx));
        gb[1] = static_cast<unsigned>(std::lround(gb[1] * fy));
        liveFx = fx;
    }
    // The opaque scene's region: the colour's, or (ACE 0.10: the colour a per-view texture, one eye wide, the opaque
    // scene still both eyes side by side) the eye's half of it.
    unsigned ob[2] = {gb[0], gb[1]};
    bool perViewColour = false;  // (set below)
    const bool glassAsked = fgGlass.load(std::memory_order_relaxed);
    AcquireSRWLockShared(&lock);
    ID3D12Resource* opaque = glassAsked ? fgOpaque : nullptr;
    if (opaque)
        opaque->AddRef();  // (released below)
    ReleaseSRWLockShared(&lock);
    D3D12_RESOURCE_DESC od{}, cd{};
    int os = -1, cs = -1;
    const auto readableState = [](int st) {
        return st >= 0 && (st & (D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) != 0;
    };
    if (!glassAsked) {
        glassWhy = kGlassNotAsked;
    } else if (!opaque) {
        glassWhy = "the game's opaque scene (opaqueSceneBlur) not found by the replay yet";
    } else if (!e.color) {
        glassWhy = "the game's evaluation has no colour";
    } else {
        od = opaque->GetDesc();
        cd = e.color->GetDesc();
        if (od.SampleDesc.Count != 1 || cd.SampleDesc.Count != 1 ||
            (od.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || (cd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
            glassWhy = "the opaque scene or the colour is multisampled or depth-stencil";
        else if ((od.Width != cd.Width || od.Height != cd.Height) &&
                 !(perViewColour = od.Width == 2 * cd.Width && od.Height == cd.Height && gb[0] == 0))
            glassWhy = "the opaque scene and the colour differ in size (their eye regions not known to match)";
        else if ((perViewColour &&
                  (ob[0] = static_cast<unsigned>(eye) *
                           static_cast<unsigned>(std::lround(static_cast<double>(cd.Width) * liveFx))) + w > od.Width) ||
                 gb[0] + w > cd.Width || gb[1] + h > cd.Height)
            glassWhy = "the eye's region is past the colour";
        else if ((cs = watched_state(eye_watch(eye, 0), e.color)) < 0)
            glassWhy = "the colour's state not seen yet";
        else if ((os = watched_state(kWatchOpaque, opaque)) < 0)
            glassWhy = "the opaque scene's state not seen yet";
        else if (!readableState(cs) || !readableState(os))
            glassWhy = "the colour's or the opaque scene's last transition isn't to a readable state (not read as it is)";
    }
    AcquireSRWLockExclusive(&lock);
    const uint64_t now = evaluations.load();
    fg_release_due(now);
    const int index = fgNext[eye];
    FgSlot& s = fgRing[eye][index];
    unsigned mw = s.w, mh = s.h, dw = s.w, dh = s.h;
    ID3D12Resource* m = fg_texture(s.motion, s.motionFrom, e.motion, w, h, mw, mh);
    ID3D12Resource* d = depthOk && m ? fg_texture(s.depth, s.depthFrom, e.depth, w, h, dw, dh) : nullptr;
    if (!depthOk && s.depth) {  // no depth any more: ours retired
        fgOld.push_back({s.depth, now + 64});
        s.depth = nullptr;
    }
    unsigned rw = s.w, rh = s.h;
    ID3D12Resource* r = !*reactiveWhy && m ? fg_texture(s.reactive, s.reactiveFrom, e.bias, w, h, rw, rh) : nullptr;
    if (!*reactiveWhy && m && !r)
        reactiveWhy = "a texture of ours for it couldn't be made";
    ID3D12Resource *go = nullptr, *gc = nullptr;
    if (!*glassWhy && m) {
        unsigned ow = s.w, oh = s.h, cw = s.w, ch = s.h;
        go = fg_texture(s.opaque, s.opaqueFrom, opaque, w, h, ow, oh);
        gc = go ? fg_texture(s.composed, s.composedFrom, e.color, w, h, cw, ch) : nullptr;
        if (!go || !gc) {
            go = gc = nullptr;
            glassWhy = "a texture of ours for them couldn't be made";
        }
    }
    s.w = w;
    s.h = h;
    ReleaseSRWLockExclusive(&lock);
    if (!m) {
        if (opaque)
            opaque->Release();
        return;
    }
    const struct {
        ID3D12Resource *game, *ours;
        const unsigned* base;
        int state;
    } copies[5] = {{e.motion, m, mb, ms}, {e.depth, d, db, ds}, {e.bias, r, rb, bs}, {opaque, go, ob, os},
                   {e.color, gc, gb, cs}};
    const int stamp = stamp_begin(l, kStampEyes);  // (the 'ace framegen cost' line)
    for (const auto& c : copies) {
        if (!c.ours)
            continue;
        const auto was = static_cast<D3D12_RESOURCE_STATES>(c.state);
        const bool readable = (was & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
        const auto move = c.game == opaque ? transition0 : transition;  // the opaque scene: its mip 0 alone
        if (!readable)
            move(l, c.game, was, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(l, c.ours, kFramegenState, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(l, c.ours, 0, 0, c.game, c.base[0], c.base[1], w, h);
        transition(l, c.ours, D3D12_RESOURCE_STATE_COPY_DEST, kFramegenState);
        if (!readable)
            move(l, c.game, D3D12_RESOURCE_STATE_COPY_SOURCE, was);
    }
    stamp_end(l, stamp);
    AcquireSRWLockExclusive(&lock);
    FramegenCopy& c = s.copy;
    c.sequence = e.sequence;
    c.motion = m;
    c.depth = d;
    c.width = w;
    c.height = h;
    std::memcpy(c.motionBase, mb, sizeof(c.motionBase));
    std::memcpy(c.depthBase, db, sizeof(c.depthBase));
    std::memcpy(c.jitter, e.jitter, sizeof(c.jitter));
    std::memcpy(c.motionScale, e.motionScale, sizeof(c.motionScale));
    c.frameTime = e.frameTime;
    c.motionName = e.motionName;
    c.depthName = e.depthName;
    c.depthStaged = false;
    c.motionSamples = md.SampleDesc.Count;
    c.motionFormat = static_cast<int>(md.Format);
    c.depthSamples = e.depth ? e.depth->GetDesc().SampleDesc.Count : 0;
    c.depthFormat = e.depth ? static_cast<int>(e.depth->GetDesc().Format) : 0;
    c.reactive = FramegenReactive{};
    c.reactive.texture = r;
    std::memcpy(c.reactive.base, rb, sizeof(rb));
    c.reactive.name = e.biasName;
    c.reactive.format = e.bias ? static_cast<int>(bd.Format) : 0;
    c.reactive.sourceW = e.bias ? static_cast<unsigned>(bd.Width) : 0;
    c.reactive.sourceH = e.bias ? bd.Height : 0;
    c.reactive.why = reactiveWhy;
    c.glass = FramegenGlass{};
    c.glass.opaque = go;
    c.glass.composed = gc;
    std::memcpy(c.glass.base, gb, sizeof(gb));
    c.glass.opaqueName = opaque ? name_of(opaque) : "";
    c.glass.composedName = e.colorName;
    c.glass.opaqueFormat = static_cast<int>(od.Format);
    c.glass.composedFormat = static_cast<int>(cd.Format);
    c.glass.opaqueState = os;
    c.glass.composedState = cs;
    c.glass.opaqueW = static_cast<unsigned>(od.Width), c.glass.opaqueH = od.Height;
    c.glass.composedW = static_cast<unsigned>(cd.Width), c.glass.composedH = cd.Height;
    c.glass.why = glassWhy;
    fgLatest[eye] = index;
    fgNext[eye] = (index + 1) % kFgRing;
    ReleaseSRWLockExclusive(&lock);
    if (opaque)
        opaque->Release();
    fgMade.fetch_add(1, std::memory_order_relaxed);
    if (r)
        fgReactiveMade.fetch_add(1, std::memory_order_relaxed);
    if (go)
        fgGlassMade.fetch_add(1, std::memory_order_relaxed);
    // The glass inputs: their first copy per eye, and going or coming back (ten times a session), with why.
    static std::atomic<int> glassLogged{0}, glassHad{-1}, glassChanges{0};
    if (go && glassLogged.fetch_add(1) < 2)
        logf("ace framegen: eye %d's glass inputs copied after the game's DLSS: the opaque scene %s (format %d, %llux%u, "
             "its last transition to 0x%x, mip 0) and the colour DLSS is given %s (format %d, %llux%u, 0x%x), both from "
             "%u,%u, %ux%u into ours at 0,0: the core's glass mask is their difference",
             eye, name_of(opaque).c_str(), static_cast<int>(od.Format), static_cast<unsigned long long>(od.Width),
             od.Height, static_cast<unsigned>(os), e.colorName.c_str(), static_cast<int>(cd.Format),
             static_cast<unsigned long long>(cd.Width), cd.Height, static_cast<unsigned>(cs), gb[0], gb[1], w, h);
    if (const int before = glassHad.exchange(go ? 1 : 0); before != (go ? 1 : 0) && glassChanges.fetch_add(1) < 10)
        logf("ace framegen: eye %d's glass inputs %s%s (eyes copied so far %llu, with them %llu)", eye,
             go ? "copied" : "NONE: ", go ? "" : glassWhy, static_cast<unsigned long long>(fgMade.load()),
             static_cast<unsigned long long>(fgGlassMade.load()));
    if (fgLogged.fetch_add(1) < 2)
        logf("ace framegen: eye %d's vectors (%s, states 0x%x) and depth (%s, 0x%x) copied after the game's DLSS: %ux%u from "
             "%u,%u / %u,%u into ours at 0,0 (resting in 0x%x); the reactive mask: %s %s (format %d, %ux%u, state 0x%x) "
             "from %u,%u%s%s",
             eye, e.motionName.c_str(), ms, d ? e.depthName.c_str() : "not copied", ds, w, h, mb[0], mb[1], db[0], db[1],
             static_cast<unsigned>(kFramegenState), r ? "the game's bias mask" : "NONE", e.bias ? e.biasName.c_str() : "",
             e.bias ? static_cast<int>(bd.Format) : 0, e.bias ? static_cast<unsigned>(bd.Width) : 0u, e.bias ? bd.Height : 0u,
             bs, rb[0], rb[1], *reactiveWhy ? ": " : "", reactiveWhy);
    // The bias mask going or coming back with the vectors, logged (ten times a session).
    static std::atomic<int> reactiveHad{-1}, reactiveChanges{0};
    const int has = r ? 1 : 0;
    if (const int before = reactiveHad.exchange(has); before >= 0 && before != has && reactiveChanges.fetch_add(1) < 10)
        logf("ace framegen: eye %d's reactive mask %s%s (eyes copied so far %llu, with the mask %llu)", eye,
             r ? "back: the game's bias mask " : "gone: ", r ? e.biasName.c_str() : reactiveWhy,
             static_cast<unsigned long long>(fgMade.load()), static_cast<unsigned long long>(fgReactiveMade.load()));
}

}  // namespace

// Frame generation's focus views (focus_ngx.h FocusSource): both focus eyes' vectors and depth copied into views 2-3's
// next slots of ours, the sources put back in their states.
void framegen_focus_after(ID3D12GraphicsCommandList* l, const FocusSource& f) {
    if (!fgCopies.load(std::memory_order_relaxed) || fgPaused.load(std::memory_order_relaxed) || !l || !f.motion ||
        !f.width || !f.height)
        return;
    const auto once = [](std::atomic<bool>& said, const char* line) {
        if (!said.exchange(true))
            log_line(line);
    };
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        static std::atomic<bool> said{false};
        once(said, "ace framegen: focus: our focus DLSS on a list that isn't direct: no focus vectors");
        return;
    }
    const D3D12_RESOURCE_DESC md = f.motion->GetDesc();
    if (framegen_copy_way((md.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0, md.SampleDesc.Count, md.Format) !=
        FramegenCopyWay::direct) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            logf("ace framegen: focus: the focus vectors (%s) can't be copied in part (%u samples, format %d): no focus "
                 "vectors (the periphery's in the box)",
                 f.motionName.c_str(), md.SampleDesc.Count, static_cast<int>(md.Format));
        return;
    }
    const D3D12_RESOURCE_DESC dd = f.depth ? f.depth->GetDesc() : D3D12_RESOURCE_DESC{};
    const FramegenCopyWay depthWay =
        f.depth ? framegen_copy_way((dd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0, dd.SampleDesc.Count, dd.Format)
                : FramegenCopyWay::none;
    if (f.depth && depthWay == FramegenCopyWay::none) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            logf("ace framegen: focus: the focus depth (%s) can't be copied (%u samples, format %d): focus vectors "
                 "without depth",
                 f.depthName.c_str(), dd.SampleDesc.Count, static_cast<int>(dd.Format));
    }
    const unsigned w = f.width, h = f.height;
    for (int e = 0; e < 2; ++e)
        if (f.base[e][0] + w > md.Width || f.base[e][1] + h > md.Height ||
            (depthWay != FramegenCopyWay::none && (f.base[e][0] + w > dd.Width || f.base[e][1] + h > dd.Height))) {
            static std::atomic<bool> said{false};
            if (!said.exchange(true))
                logf("ace framegen: focus: eye %d's %ux%u at %u,%u is past the sources (%llux%u, %llux%u): no focus "
                     "vectors",
                     e, w, h, f.base[e][0], f.base[e][1], static_cast<unsigned long long>(md.Width), md.Height,
                     static_cast<unsigned long long>(dd.Width), dd.Height);
            return;
        }
    ID3D12Resource *m[2] = {}, *d[2] = {}, *stage = nullptr;
    int index[2] = {};
    AcquireSRWLockExclusive(&lock);
    const uint64_t now = evaluations.load();
    fg_release_due(now);
    if (depthWay == FramegenCopyWay::staged) {
        stage = fg_texture(fgStage.ours, fgStage.from, f.depth, static_cast<unsigned>(dd.Width), dd.Height, fgStage.w,
                           fgStage.h, true);
        fgStage.w = static_cast<unsigned>(dd.Width);
        fgStage.h = dd.Height;
    }
    const bool depthOk = depthWay == FramegenCopyWay::direct || (depthWay == FramegenCopyWay::staged && stage);
    // The glass inputs (FramegenGlass): both single-sample, as large as the vectors' source, each eye's region in them.
    const char* glassWhy = !fgGlass.load(std::memory_order_relaxed) ? kGlassNotAsked
                           : f.glassWhy && *f.glassWhy                ? f.glassWhy
                                                                      : "";
    const D3D12_RESOURCE_DESC od = f.opaque ? f.opaque->GetDesc() : D3D12_RESOURCE_DESC{};
    const D3D12_RESOURCE_DESC cd = f.colour ? f.colour->GetDesc() : D3D12_RESOURCE_DESC{};
    if (!*glassWhy) {
        if (!f.opaque || !f.colour)
            glassWhy = "the focus scene before or after its translucent layers not given";
        else if (od.SampleDesc.Count != 1 || cd.SampleDesc.Count != 1)
            glassWhy = "the focus opaque scene or colour is multisampled";
        else
            for (int e = 0; e < 2; ++e)
                if (f.base[e][0] + w > std::min<UINT64>(od.Width, cd.Width) || f.base[e][1] + h > std::min(od.Height, cd.Height))
                    glassWhy = "a focus eye's region is past the opaque scene or the colour";
    }
    ID3D12Resource *go[2] = {}, *gc[2] = {};
    for (int e = 0; e < 2; ++e) {
        index[e] = fgNext[2 + e];
        FgSlot& s = fgRing[2 + e][index[e]];
        unsigned mw = s.w, mh = s.h, dw = s.w, dh = s.h;
        m[e] = fg_texture(s.motion, s.motionFrom, f.motion, w, h, mw, mh);
        d[e] = depthOk && m[e] ? fg_texture(s.depth, s.depthFrom, f.depth, w, h, dw, dh) : nullptr;
        if (!depthOk && s.depth) {  // no depth any more: ours retired
            fgOld.push_back({s.depth, now + 64});
            s.depth = nullptr;
        }
        if (!*glassWhy && m[e]) {
            unsigned ow = s.w, oh = s.h, cw = s.w, ch = s.h;
            go[e] = fg_texture(s.opaque, s.opaqueFrom, f.opaque, w, h, ow, oh);
            gc[e] = go[e] ? fg_texture(s.composed, s.composedFrom, f.colour, w, h, cw, ch) : nullptr;
        }
        s.w = w;
        s.h = h;
    }
    if (!*glassWhy && (!go[0] || !go[1] || !gc[0] || !gc[1])) {
        go[0] = go[1] = gc[0] = gc[1] = nullptr;
        glassWhy = "a texture of ours for them couldn't be made";
    }
    ReleaseSRWLockExclusive(&lock);
    if (!m[0] || !m[1])
        return;
    const auto from_state = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES was, bool to) {
        if (!(was & D3D12_RESOURCE_STATE_COPY_SOURCE))
            to ? transition(l, r, was, D3D12_RESOURCE_STATE_COPY_SOURCE) : transition(l, r, D3D12_RESOURCE_STATE_COPY_SOURCE, was);
    };
    const auto into_ours = [&](ID3D12Resource* ours, ID3D12Resource* src, const unsigned (&b)[2]) {
        transition(l, ours, kFramegenState, D3D12_RESOURCE_STATE_COPY_DEST);
        copy_region(l, ours, 0, 0, src, b[0], b[1], w, h);
        transition(l, ours, D3D12_RESOURCE_STATE_COPY_DEST, kFramegenState);
    };
    const int stamp = stamp_begin(l, kStampFocus);  // (the 'ace framegen cost' line)
    from_state(f.motion, f.motionState, true);
    for (int e = 0; e < 2; ++e)
        into_ours(m[e], f.motion, f.base[e]);
    from_state(f.motion, f.motionState, false);
    const bool haveDepth = d[0] && d[1];
    if (haveDepth) {
        from_state(f.depth, f.depthState, true);
        ID3D12Resource* src = f.depth;
        if (stage) {  // the whole depth-stencil resource first (D3D12 copies one only whole), then its halves
            transition(l, stage, kFramegenState, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION to{stage, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
                from{f.depth, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            to.SubresourceIndex = from.SubresourceIndex = 0;
            l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);  // (subresource 0 whole: no box)
            transition(l, stage, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            src = stage;
        }
        for (int e = 0; e < 2; ++e)
            into_ours(d[e], src, f.base[e]);
        if (stage)
            transition(l, stage, D3D12_RESOURCE_STATE_COPY_SOURCE, kFramegenState);
        from_state(f.depth, f.depthState, false);
    }
    const bool haveGlass = go[0] && go[1] && gc[0] && gc[1];
    if (haveGlass) {
        // the opaque scene: our refraction source, mip 0 alone (its mips 1-3 rest with it)
        if (!(f.opaqueState & D3D12_RESOURCE_STATE_COPY_SOURCE))
            transition0(l, f.opaque, f.opaqueState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (int e = 0; e < 2; ++e)
            into_ours(go[e], f.opaque, f.base[e]);
        if (!(f.opaqueState & D3D12_RESOURCE_STATE_COPY_SOURCE))
            transition0(l, f.opaque, D3D12_RESOURCE_STATE_COPY_SOURCE, f.opaqueState);
        if (f.colour != f.opaque) {
            from_state(f.colour, f.colourState, true);
            for (int e = 0; e < 2; ++e)
                into_ours(gc[e], f.colour, f.base[e]);
            from_state(f.colour, f.colourState, false);
        }
    }
    stamp_end(l, stamp);
    AcquireSRWLockExclusive(&lock);
    for (int e = 0; e < 2; ++e) {
        FramegenCopy& c = fgRing[2 + e][index[e]].copy;
        c.sequence = f.sequence[e];
        c.motion = m[e];
        c.depth = haveDepth ? d[e] : nullptr;
        c.width = w;
        c.height = h;
        std::memcpy(c.motionBase, f.base[e], sizeof(c.motionBase));
        std::memcpy(c.depthBase, f.base[e], sizeof(c.depthBase));
        std::memcpy(c.jitter, f.jitter[e], sizeof(c.jitter));
        std::memcpy(c.motionScale, f.motionScale[e], sizeof(c.motionScale));
        c.frameTime = f.frameTime;
        c.motionName = f.motionName;
        c.depthName = f.depthName;
        c.depthStaged = haveDepth && stage;
        c.motionSamples = md.SampleDesc.Count;
        c.motionFormat = static_cast<int>(md.Format);
        c.depthSamples = f.depth ? dd.SampleDesc.Count : 0;
        c.depthFormat = f.depth ? static_cast<int>(dd.Format) : 0;
        c.reactive = FramegenReactive{};
        c.reactive.why = "our focus DLSS is given no bias mask";
        c.glass = FramegenGlass{};
        c.glass.opaque = haveGlass ? go[e] : nullptr;
        c.glass.composed = haveGlass ? gc[e] : nullptr;
        std::memcpy(c.glass.base, f.base[e], sizeof(c.glass.base));
        c.glass.opaqueName = f.opaqueName;
        c.glass.composedName = f.colourName;
        c.glass.opaqueFormat = static_cast<int>(od.Format);
        c.glass.composedFormat = static_cast<int>(cd.Format);
        c.glass.opaqueState = static_cast<int>(f.opaqueState);
        c.glass.composedState = static_cast<int>(f.colourState);
        c.glass.opaqueW = static_cast<unsigned>(od.Width), c.glass.opaqueH = od.Height;
        c.glass.composedW = static_cast<unsigned>(cd.Width), c.glass.composedH = cd.Height;
        c.glass.why = haveGlass ? "" : glassWhy;
        fgLatest[2 + e] = index[e];
        fgNext[2 + e] = (index[e] + 1) % kFgRing;
    }
    ReleaseSRWLockExclusive(&lock);
    fgFocusMade.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> glassHad{-1}, glassChanges{0};
    if (const int before = glassHad.exchange(haveGlass ? 1 : 0); before != (haveGlass ? 1 : 0) && glassChanges.fetch_add(1) < 10)
        logf("ace framegen: focus: the glass inputs %s%s%s", haveGlass ? "copied after our focus DLSS: the opaque scene " : "NONE: ",
             haveGlass ? (f.opaqueName + " (mip 0) and the colour " + f.colourName + ", format " +
                          std::to_string(static_cast<int>(od.Format)) + " and " + std::to_string(static_cast<int>(cd.Format)) +
                          ", " + std::to_string(w) + "x" + std::to_string(h) + " per focus eye")
                             .c_str()
                       : glassWhy,
             haveGlass ? ": the core's glass mask in the focus box is their difference" : "");
    if (fgFocusLogged.fetch_add(1) < 2)
        logf("ace framegen: focus: both focus views' vectors (%s, format %d, states 0x%x) and depth (%s, format %d%s, "
             "states 0x%x) copied after our focus DLSS: %ux%u from %u,%u and %u,%u into ours at 0,0 (resting in 0x%x)",
             f.motionName.c_str(), static_cast<int>(md.Format), static_cast<unsigned>(f.motionState),
             haveDepth ? f.depthName.c_str() : "not copied", static_cast<int>(dd.Format),
             stage ? ", depth-stencil: copied whole into a stage first" : "", static_cast<unsigned>(f.depthState), w, h,
             f.base[0][0], f.base[0][1], f.base[1][0], f.base[1][1], static_cast<unsigned>(kFramegenState));
}

uint64_t framegen_focus_copies_made() { return fgFocusMade.load(); }

namespace {

// The game's evaluation through `run`, then frame generation's copies after it on the same list.
template <class Run>
NVSDK_NGX_Result evaluated(ID3D12GraphicsCommandList* l, const EyeEval& e, int eye, Run run) {
    const NVSDK_NGX_Result r = run();
    if (ok(r))
        framegen_after(l, e, eye);
    if (ok(r))
        if (const AfterEvaluation after = afterEvaluation.load()) after(l, e, eye);
    return r;
}

// The game's parameter bag as live_dlss reads it (its keys to NGX's names).
struct LiveBag {
    Bag* b;
    static const char* name(live_dlss::Key k) {
        switch (k) {
            case live_dlss::kJitterX:
                return NVSDK_NGX_Parameter_Jitter_Offset_X;
            case live_dlss::kJitterY:
                return NVSDK_NGX_Parameter_Jitter_Offset_Y;
            case live_dlss::kMvScaleX:
                return NVSDK_NGX_Parameter_MV_Scale_X;
            case live_dlss::kMvScaleY:
                return NVSDK_NGX_Parameter_MV_Scale_Y;
            case live_dlss::kReset:
                return NVSDK_NGX_Parameter_Reset;
        }
        return NVSDK_NGX_Parameter_Reset;
    }
    void set_f(live_dlss::Key k, float v) { b->Set(name(k), v); }
    void set_i(live_dlss::Key k, int v) { b->Set(name(k), v); }
};
// Each of the game's evaluations with a region known: counted; one line per eye when its region starts or changes
// (the sizes, the jitter told before and after, the vectors' unit, the reset, the boxes the core copies).
void live_note(int eye, const live_dlss::Region& r, const live_dlss::Told& t, const live_dlss::Fix& f) {
    liveEvals.fetch_add(1, std::memory_order_relaxed);
    if (f.region) liveLive.fetch_add(1, std::memory_order_relaxed);
    if (f.setJitter) liveCorrected.fetch_add(1, std::memory_order_relaxed);
    if (f.setReset) liveResets.fetch_add(1, std::memory_order_relaxed);
    if (f.setMv) liveMvUv.fetch_add(1, std::memory_order_relaxed);
    if (f.region && f.unit == live_dlss::MvUnit::kUnknown) {
        liveMvUnknown.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 2)
            logf(
                "focus dlss: live region: eye %d: the game's MV scale %.6g,%.6g is neither 1,1 (pixels) nor its launch "
                "eye %ux%u (uv): left as told (the mod holds the launch size)",
                eye, t.mvScale[0], t.mvScale[1], r.launchW, r.launchH);
    }
    static std::atomic<uint64_t> saidKey[2] = {};
    const uint64_t key = (uint64_t{r.on() ? r.w : 0} | uint64_t{r.on() ? r.h : 0} << 16 | uint64_t{r.launchW} << 32 |
                          uint64_t{r.launchH} << 48) +
                         1;
    if (saidKey[eye & 1].exchange(key) == key) return;
    if (!f.region) {
        logf(
            "focus dlss: live region: eye %d: the launch size %ux%u again: the game's values as told (jitter "
            "%.4f,%.4f), reset %d -> %d",
            eye, r.launchW, r.launchH, t.jitter[0], t.jitter[1], t.reset, f.setReset ? f.reset : t.reset);
        return;
    }
    const unsigned lw = r.w, lh = r.h;
    logf(
        "focus dlss: live region: eye %d: launch %ux%u -> live %ux%u (%.1f%% x %.1f%%): jitter told %.4f,%.4f -> "
        "%.4f,%.4f; vectors %s, MV scale %.6g,%.6g -> %.6g,%.6g; reset %d -> %d; evaluated: the game's %ux%u inputs as "
        "it copied them (the eyes drawn packed into the atlas, each region %ux%u at x eye x %u of it: the core's "
        "'live eyes' lines say whether it left the game's halves as given or moved them to the top left); the game's "
        "values put back after its call",
        eye, r.launchW, r.launchH, lw, lh, r.fx() * 100, r.fy() * 100, t.jitter[0], t.jitter[1],
        f.setJitter ? f.jitter[0] : t.jitter[0], f.setJitter ? f.jitter[1] : t.jitter[1],
        live_dlss::mv_unit_name(f.unit), t.mvScale[0], t.mvScale[1], f.setMv ? f.mvScale[0] : t.mvScale[0],
        f.setMv ? f.mvScale[1] : t.mvScale[1], t.reset, f.setReset ? f.reset : t.reset, r.launchW, r.launchH, lw, lh,
        lw);
}

thread_local int evaluateDepth = 0;  // this thread inside the game's NGX evaluation (our observer's calls included)
struct EvaluateScope {
    EvaluateScope() { ++evaluateDepth; }
    ~EvaluateScope() { --evaluateDepth; }
};

NVSDK_NGX_Result evaluateHook(ID3D12GraphicsCommandList* l, const NVSDK_NGX_Handle* h, const Bag* bag, void* callback) {
    const EvaluateScope inside;
    release_old_features();
    if (bag) {
        EyeEval e;
        e.color = get_res(bag, NVSDK_NGX_Parameter_Color);
        e.motion = get_res(bag, NVSDK_NGX_Parameter_MotionVectors);
        if (e.color && e.motion) {  // a DLSS (SuperSampling) evaluation
            e.depth = get_res(bag, NVSDK_NGX_Parameter_Depth);
            e.output = get_res(bag, NVSDK_NGX_Parameter_Output);
            e.exposure = get_res(bag, NVSDK_NGX_Parameter_ExposureTexture);
            e.transparency = get_res(bag, NVSDK_NGX_Parameter_TransparencyMask);
            e.bias = get_res(bag, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask);
            e.biasName = name_of(e.bias);
            e.biasBase[0] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X);
            e.biasBase[1] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y);
            e.colorName = name_of(e.color);
            e.depthName = name_of(e.depth);
            e.motionName = name_of(e.motion);
            e.outputName = name_of(e.output);
            e.exposureName = name_of(e.exposure);
            e.jitter[0] = get_f(bag, NVSDK_NGX_Parameter_Jitter_Offset_X);
            e.jitter[1] = get_f(bag, NVSDK_NGX_Parameter_Jitter_Offset_Y);
            bool has = false;
            e.motionScale[0] = get_f(bag, NVSDK_NGX_Parameter_MV_Scale_X, &has);
            if (!has)
                e.motionScale[0] = 1;
            e.motionScale[1] = get_f(bag, NVSDK_NGX_Parameter_MV_Scale_Y, &has);
            if (!has)
                e.motionScale[1] = 1;
            e.preExposure = get_f(bag, NVSDK_NGX_Parameter_DLSS_Pre_Exposure, &e.hasPreExposure);
            e.exposureScale = get_f(bag, NVSDK_NGX_Parameter_DLSS_Exposure_Scale, &e.hasExposureScale);
            e.sharpness = get_f(bag, NVSDK_NGX_Parameter_Sharpness);
            e.frameTime = get_f(bag, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, &e.hasFrameTime);
            e.reset = get_i(bag, NVSDK_NGX_Parameter_Reset);
            e.renderW = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width);
            e.renderH = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
            e.colorBase[0] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X);
            e.colorBase[1] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y);
            e.depthBase[0] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X);
            e.depthBase[1] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y);
            e.motionBase[0] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X);
            e.motionBase[1] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y);
            e.outputBase[0] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X);
            e.outputBase[1] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y);
            const uint64_t n = evaluations.fetch_add(1);
            e.sequence = n + 1;
            e.list = l;
            e.lifetime = generation.load();
            // The right eye: the colour subrect starts past x 0 (one double-wide target, ACE 0.9); with separate targets per
            // eye, both at 0 (ACE 0.10: dlss_color_view0 / _view1, its per-view textures), the textures' names decide.
            const bool perView = e.colorName.find("_view1") != std::string::npos || e.outputName.find("_view1") != std::string::npos;
            const int eye = perView || e.colorBase[0] > 0 ? 1 : (e.colorBase[0] == 0 && e.outputBase[0] > 0 ? 1 : 0);
            AcquireSRWLockExclusive(&lock);
            eyes[eye] = e;
            ReleaseSRWLockExclusive(&lock);
            // Once per eye a session: what the game tells NGX with its vectors (the convention frame generation's head
            // removal must match: MV scale, the jitter, the subrects, the vectors' texture).
            static std::atomic<int> told[2] = {0, 0};
            if (!told[eye].exchange(1)) {
                const CreateInfo created = create_info();
                logf(
                    "focus dlss: the game's evaluation, eye %d (once): motion %s base %u,%u, MV scale %.9g,%.9g (%s); "
                    "jitter "
                    "%.4f,%.4f (NGX's render px; told x%.2f of x); render subrect %ux%u; colour %s base %u,%u; depth "
                    "%s "
                    "base %u,%u; reset %d; frame time %s%.3g ms; create flags 0x%x (MVJittered %d, MVLowRes %d, "
                    "DepthInverted %d)",
                    eye, describe(e.motion).c_str(), e.motionBase[0], e.motionBase[1], e.motionScale[0],
                    e.motionScale[1],
                    // (within 1e-4: ACE 0.10.2 hands a scale a rounding off 1, printed "1" by %g)
                    std::fabs(e.motionScale[0] - 1.0f) < 1e-4f && std::fabs(e.motionScale[1] - 1.0f) < 1e-4f
                        ? "render px, towards the frame before, as DLSS reads them"
                        : "NOT 1,1: the vectors are scaled by it into render px",
                    e.jitter[0], e.jitter[1], jitterX.load(), e.renderW, e.renderH, describe(e.color).c_str(),
                    e.colorBase[0], e.colorBase[1], describe(e.depth).c_str(), e.depthBase[0], e.depthBase[1], e.reset,
                    e.hasFrameTime ? "" : "(unset) ", e.frameTime, static_cast<unsigned>(created.flags),
                    (created.flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) ? 1 : 0,
                    (created.flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) ? 1 : 0,
                    (created.flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) ? 1 : 0);
            }
            const bool traceIt = trace_due(h);
            if (traceIt) {
                logd("focus dlss: game evaluation %llu (handle %p, eye %d): colour %s base %u,%u; depth %s base %u,%u; motion "
                     "%s base %u,%u scale %.4g,%.4g; output %s base %u,%u; render %ux%u",
                     static_cast<unsigned long long>(n), static_cast<const void*>(h), eye, describe(e.color).c_str(),
                     e.colorBase[0], e.colorBase[1], describe(e.depth).c_str(), e.depthBase[0], e.depthBase[1],
                     describe(e.motion).c_str(), e.motionBase[0], e.motionBase[1], e.motionScale[0], e.motionScale[1],
                     describe(e.output).c_str(), e.outputBase[0], e.outputBase[1], e.renderW, e.renderH);
                logd("focus dlss:   jitter %.4f,%.4f (NGX told %.4f,%.4f); exposure texture %s; pre-exposure %s%.4g; exposure "
                     "scale %s%.4g; sharpness %.3g; frame time %s%.3g ms; reset %d; transparency mask %s; bias mask %s",
                     e.jitter[0], e.jitter[1], e.jitter[0] * jitterX.load(),
                     e.jitter[1], describe(e.exposure).c_str(),
                     e.hasPreExposure ? "" : "(unset) ", e.preExposure, e.hasExposureScale ? "" : "(unset) ",
                     e.exposureScale, e.sharpness, e.hasFrameTime ? "" : "(unset) ", e.frameTime, e.reset,
                     describe(e.transparency).c_str(), describe(e.bias).c_str());
            }
            // Live eyes with the game's own DLSS: its evaluation of a region drawn smaller than the launch size told
            // in that region's pixels (live_dlss.h), the game's values put back after its call. Not with the replay's
            // own live feature (eyeLiveState).
            live_dlss::Told gameTold;
            live_dlss::Fix liveFix;
            const LiveRegionOf regionOf = liveRegionOf.load(std::memory_order_acquire);
            if (regionOf && !eyeLiveState.load(std::memory_order_relaxed)) {
                live_dlss::Region r;
                if (regionOf(l, r)) {
                    gameTold.jitter[0] = e.jitter[0];
                    gameTold.jitter[1] = e.jitter[1];
                    gameTold.mvScale[0] = e.motionScale[0];
                    gameTold.mvScale[1] = e.motionScale[1];
                    gameTold.reset = e.reset;
                    AcquireSRWLockExclusive(&liveSeenLock);
                    liveFix = live_dlss::plan(r, gameTold, liveSeen[eye], {}, jitterX.load());
                    ReleaseSRWLockExclusive(&liveSeenLock);
                    live_note(eye, r, gameTold, liveFix);
                }
            }
            // The horizontal jitter NGX is told, as really drawn (set_options): the kept evaluation holds the game's.
            if (const float sx = jitterX.load(); sx != 1.0f && !liveFix.setJitter)
                const_cast<Bag*>(bag)->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, e.jitter[0] * sx);
            // (applied now; the game's own values put back when this detour returns to the game, after its call)
            LiveBag liveBag{const_cast<Bag*>(bag)};
            const live_dlss::Restore<LiveBag> liveRestore(liveBag, gameTold, liveFix);  // (tests/ace_live_eyes_test)
            bool fresh = false;
            // The live periphery: the eye is drawn smaller, into the top left of its targets: the regions NGX is given,
            // and a feature of ours of that size. (The kept evaluation `e` holds the game's own values.)
            if (const uint64_t live = eyeLiveState.load(std::memory_order_relaxed)) {
                const double fx = static_cast<double>(live & 0xffff) / static_cast<double>((live >> 32) & 0xffff);
                const double fy = static_cast<double>((live >> 16) & 0xffff) / static_cast<double>(live >> 48);
                if (const NVSDK_NGX_Handle* const mine = live_feature(l, h, fx, fy, fresh)) {
                    Bag* const b = const_cast<Bag*>(bag);
                    const auto X = [fx](unsigned v) { return static_cast<unsigned>(std::lround(v * fx)); };
                    const auto Y = [fy](unsigned v) { return static_cast<unsigned>(std::lround(v * fy)); };
                    b->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, X(e.colorBase[0]));
                    b->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, Y(e.colorBase[1]));
                    b->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, X(e.depthBase[0]));
                    b->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, Y(e.depthBase[1]));
                    b->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, X(e.motionBase[0]));
                    b->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, Y(e.motionBase[1]));
                    // the bias mask's region too, when the game passes one (ACE does): left at the game's base it is
                    // read at the wrong place for the smaller eye
                    if (get_res(bag, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask)) {
                        b->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X,
                               X(get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X)));
                        b->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y,
                               Y(get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y)));
                    }
                    // the output's bases by the output region's own share (whole blocks when the game upscales)
                    const CreateInfo created = create_info();
                    unsigned ow = 0, oh = 0;
                    live_output(created.outWidth, created.outHeight, fx, fy, ow, oh);
                    const double ox = made.outWidth ? static_cast<double>(ow) / made.outWidth : fx;
                    const double oy = made.outHeight ? static_cast<double>(oh) / made.outHeight : fy;
                    b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X,
                           static_cast<unsigned>(std::lround(e.outputBase[0] * ox)));
                    b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y,
                           static_cast<unsigned>(std::lround(e.outputBase[1] * oy)));
                    b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, X(e.renderW));
                    b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, Y(e.renderH));
                    if (fresh)
                        b->Set(NVSDK_NGX_Parameter_Reset, 1);
                    if (traceIt)
                        logd("focus dlss:   evaluated by our live-periphery feature %p (%.0f%% x %.0f%%)%s",
                             static_cast<const void*>(mine), fx * 100, fy * 100, fresh ? ", reset" : "");
                    // The right eye at x 0 here too: the live periphery's smaller eye still starts past 0 of the
                    // double-wide targets, where NGX's transformer presets smear it.
                    if (eye == 1 && e.colorBase[0] > 0 && rightOwnInputs.load(std::memory_order_relaxed) &&
                        !ownPaused.load(std::memory_order_relaxed)) {
                        EyeEval lv = e;  // the regions as the bag now has them
                        lv.colorBase[0] = X(e.colorBase[0]);
                        lv.colorBase[1] = Y(e.colorBase[1]);
                        lv.depthBase[0] = X(e.depthBase[0]);
                        lv.depthBase[1] = Y(e.depthBase[1]);
                        lv.motionBase[0] = X(e.motionBase[0]);
                        lv.motionBase[1] = Y(e.motionBase[1]);
                        lv.outputBase[0] = static_cast<unsigned>(std::lround(e.outputBase[0] * ox));
                        lv.outputBase[1] = static_cast<unsigned>(std::lround(e.outputBase[1] * oy));
                        lv.renderW = X(e.renderW);
                        lv.renderH = Y(e.renderH);
                        static std::atomic<int> liveOwnLogged{0};
                        if (liveOwnLogged.fetch_add(1) < 2)
                            logf("focus dlss: live periphery: the right eye from inputs of its own at x 0 (render %ux%u, "
                                 "output %ux%u)", lv.renderW, lv.renderH, ow, oh);
                        return evaluated(l, e, eye, [&] { return evaluate_own(l, mine, b, lv, callback, ow, oh); });
                    }
                    return evaluated(l, e, eye, [&] { return evaluateOriginal(l, mine, bag, callback); });
                }
            }
            const NVSDK_NGX_Handle* const use = eye_feature(l, h, fresh);
            if (fresh)  // another feature than last frame's: no history of its own
                const_cast<Bag*>(bag)->Set(NVSDK_NGX_Parameter_Reset, 1);
            if (traceIt)
                logd("focus dlss:   evaluated by %s %p%s", use == h ? "the game's own feature" : "our remade feature",
                     static_cast<const void*>(use), fresh ? ", reset" : "");
            // (the right eye's own inputs: only past x 0 of a double-wide target; ACE 0.10's per-view textures start at 0)
            if (eye == 1 && e.colorBase[0] > 0 && rightOwnInputs.load(std::memory_order_relaxed) && !ownPaused.load(std::memory_order_relaxed))
                return evaluated(l, e, eye, [&] { return evaluate_own(l, use, const_cast<Bag*>(bag), e, callback); });
            return evaluated(l, e, eye, [&] { return evaluateOriginal(l, use, bag, callback); });
        }
    }
    return evaluateOriginal(l, h, bag, callback);
}

void forget_game_features(const char* which) {
    AcquireSRWLockExclusive(&lock);
    const size_t n = gameFeatures.size();
    gameFeatures.clear();
    oldFeatures.clear();
    ReleaseSRWLockExclusive(&lock);
    logf("focus dlss: the game shut NGX down (%s): every feature made before is gone, ours too (%zu of its own recorded); ours are "
         "made again, not released",
         which, n);
}

// Exclusive against our NGX calls; but a shutdown reached on a thread inside one of them (it holds lifeLock shared)
// would wait on itself forever, so that one only bumps the generation.
template <class F>
NVSDK_NGX_Result shut_down(const char* which, F original) {
    const bool nested = lifeDepth > 0;
    if (nested)
        logf("focus dlss: %s inside one of our own NGX calls on this thread: not waited for", which);
    else
        AcquireSRWLockExclusive(&lifeLock);
    generation.fetch_add(1);
    forget_game_features(which);
    if (rightOwnInputs.load() && !ownPaused.exchange(true))
        log_line("focus dlss: the right eye's own inputs paused (NGX shut down) until the game's next feature");
    if (fgCopies.load() && !fgPaused.exchange(true))
        log_line("ace framegen: copies paused (NGX shut down) until the game's next DLSS feature: no vectors meanwhile");
    if (const ReleaseObserver o = releaseObserver.load())
        o(nullptr);
    const NVSDK_NGX_Result r = original();
    if (!nested)
        ReleaseSRWLockExclusive(&lifeLock);
    return r;
}
NVSDK_NGX_Result shutdownHook() {
    return shut_down("NVSDK_NGX_D3D12_Shutdown", [] { return shutdownOriginal(); });
}
NVSDK_NGX_Result shutdown1Hook(ID3D12Device* device) {
    return shut_down("NVSDK_NGX_D3D12_Shutdown1", [device] { return shutdown1Original(device); });
}
// The game's own releases: logged (the first few), and our record of that feature goes.
NVSDK_NGX_Result releaseHook(NVSDK_NGX_Handle* h) {
    AcquireSRWLockExclusive(&lock);
    const size_t gone = std::erase_if(gameFeatures, [&](const GameFeature& f) { return f.game == h; });
    ReleaseSRWLockExclusive(&lock);
    if (rightOwnInputs.load() && !ownPaused.exchange(true))
        log_line("focus dlss: the right eye's own inputs paused (the game releases its DLSS) until its next feature");
    if (fgCopies.load() && !fgPaused.exchange(true))
        log_line("ace framegen: copies paused (the game releases its DLSS) until its next feature: no vectors meanwhile");
    if (releasesLogged.fetch_add(1) < 16)
        logd("focus dlss: the game released a feature (%p; %s)", static_cast<const void*>(h),
             gone ? "one of its eyes'" : "not one we saw made");
    if (const ReleaseObserver o = releaseObserver.load())
        o(h);
    return releaseOriginal(h);
}

// releaseFn / destroyFn on a handle NGX may already have freed: an access violation there is caught and reported
// instead of taking the game down.
bool guarded_release(NVSDK_NGX_Handle* handle, Bag* bag) {
    __try {
        if (handle)
            releaseFn(handle);
        if (bag)
            destroyFn(bag);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

struct Feature {
    NVSDK_NGX_Handle* handle = nullptr;
    Bag* bag = nullptr;
    uint64_t generation = 0;  // NGX's lifetime it was made in
    uint64_t bytes = 0;       // about what its creation took (the adapter's usage before and after)
};
uint64_t feature_bytes(const Feature* f) {
    return f ? f->bytes : 0;
}

bool installed() { return hooked.load(); }
bool inside_evaluation() {
    return evaluateDepth > 0;
}

std::atomic<bool> noHooks{false};
void forbid() {
    if (!noHooks.exchange(true))
        log_line("focus dlss: NGX hooks forbidden for this process (focus_aa=1): none of ours is installed");
}
bool forbidden() {
    return noHooks.load();
}

bool install() {
    if (noHooks.load()) return false;
    if (hooked.load())
        return true;
    HMODULE ngx = GetModuleHandleW(L"_nvngx.dll");
    if (!ngx)
        return false;
    AcquireSRWLockExclusive(&lock);
    if (tried) {
        ReleaseSRWLockExclusive(&lock);
        return hooked.load();
    }
    tried = true;
    ReleaseSRWLockExclusive(&lock);
    void* create = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_CreateFeature"));
    void* evaluate = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
    allocateFn = reinterpret_cast<AllocateFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_AllocateParameters"));
    destroyFn = reinterpret_cast<DestroyFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_DestroyParameters"));
    releaseFn = reinterpret_cast<ReleaseFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_ReleaseFeature"));
    void* const shutdown = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_Shutdown"));
    void* const shutdown1 = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_Shutdown1"));
    if (!create || !evaluate || !allocateFn || !destroyFn || !releaseFn) {
        log_line("focus dlss: _nvngx.dll lacks a D3D12 export (create / evaluate / parameters / release); no focus DLSS");
        return false;
    }
    if (!minhook_ready("focus dlss", "; no focus DLSS")) {
        return false;
    }
    int s = hook_create(create, reinterpret_cast<void*>(&createHook), reinterpret_cast<void**>(&createOriginal));
    {  // the parameter bags NGX hands out (for the optimal-settings query): not needed for the rest
        void* const allocate = reinterpret_cast<void*>(allocateFn);
        void* const capability = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
        if (hook_create(allocate, reinterpret_cast<void*>(&allocateHook), reinterpret_cast<void**>(&allocateFn)) == kHookOk)
            hook_queue_enable(allocate);
        if (capability && hook_create(capability, reinterpret_cast<void*>(&capabilityHook),
                                        reinterpret_cast<void**>(&capabilityOriginal)) == kHookOk)
            hook_queue_enable(capability);
        // NGX's shutdowns and the game's releases: our features do not outlive a shutdown
        if (shutdown && hook_create(shutdown, reinterpret_cast<void*>(&shutdownHook),
                                      reinterpret_cast<void**>(&shutdownOriginal)) == kHookOk)
            hook_queue_enable(shutdown);
        if (shutdown1 && hook_create(shutdown1, reinterpret_cast<void*>(&shutdown1Hook),
                                       reinterpret_cast<void**>(&shutdown1Original)) == kHookOk)
            hook_queue_enable(shutdown1);
        void* const release = reinterpret_cast<void*>(releaseFn);
        if (hook_create(release, reinterpret_cast<void*>(&releaseHook), reinterpret_cast<void**>(&releaseOriginal)) == kHookOk) {
            releaseFn = releaseOriginal;  // our own releases go past the hook
            hook_queue_enable(release);
        }
    }
    if (s == kHookOk) {
        s = hook_create(evaluate, reinterpret_cast<void*>(&evaluateHook), reinterpret_cast<void**>(&evaluateOriginal));
        if (s != kHookOk)
            hook_remove(create);
    }
    if (s == kHookOk && (s = hook_queue_enable(create)) == kHookOk && (s = hook_queue_enable(evaluate)) == kHookOk)
        s = hook_apply_queued();
    if (s != kHookOk) {
        hook_remove(create);
        hook_remove(evaluate);
        logf("focus dlss: could not detour NGX's exports (%s); no focus DLSS", hook_status_name(s));
        return false;
    }
    hooked = true;
    log_line("focus dlss: NGX's D3D12 create / evaluate exports detoured (_nvngx.dll)");
    return true;
}

void preload() {
    if (noHooks.load()) return;
    if (hooked.load() || GetModuleHandleW(L"_nvngx.dll")) {
        install();
        return;
    }
    wchar_t folder[MAX_PATH] = {};
    DWORD size = sizeof(folder);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath", RRF_RT_REG_SZ,
                     nullptr, folder, &size) != ERROR_SUCCESS) {
        log_line("focus dlss: no NGX core path registered by the driver; detours wait for the game's own load");
        return;
    }
    const std::wstring path = std::wstring(folder) + L"\\_nvngx.dll";
    if (!LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
        logf("focus dlss: NGX core not loaded early (error %lu); detours wait for the game's own load", GetLastError());
        return;
    }
    if (install())
        log_line("focus dlss: NGX core loaded early from the driver's folder; the game's DLSS creation will be seen");
}

bool latest(int eye, EyeEval& out) {
    if (eye < 0 || eye > 1)
        return false;
    AcquireSRWLockShared(&lock);
    out = eyes[eye];
    ReleaseSRWLockShared(&lock);
    return out.sequence != 0;
}

CreateInfo create_info() {
    AcquireSRWLockShared(&lock);
    const CreateInfo c = made;
    ReleaseSRWLockShared(&lock);
    return c;
}

uint64_t game_evaluations() { return evaluations.load(); }

void set_presets(int eye, int focus) {
    const int eyeBefore = eyePreset.exchange(eye), focusBefore = focusPreset.exchange(focus);
    if (eyeBefore != eye || focusBefore != focus)
        logf("focus dlss: presets: the eyes (periphery) %d, the focus views %d (0: the game's own)", eye, focus);
}

int focus_preset() { return focusPreset.load(); }

void set_options(float jitter, bool dlaa, bool remakeEyes) {
    jitterX.store(jitter);
    peripheryDlaa.store(dlaa);
    eyeRemake.store(remakeEyes);
}

float jitter_x() { return jitterX.load(); }
void set_right_own_inputs(bool on) { rightOwnInputs.store(on); }
bool right_own_inputs() { return rightOwnInputs.load(std::memory_order_relaxed); }
bool watching() { return watchOn.load(std::memory_order_relaxed); }
void note_transition(ID3D12Resource* r, D3D12_RESOURCE_STATES after) {
    for (Watch& w : watched)
        if (w.r.load(std::memory_order_relaxed) == r)
            w.state.store(static_cast<int>(after), std::memory_order_relaxed);
}

void note_focus_running(bool running) { focusRunning.store(running); }

State state() {
    const CreateInfo c = create_info();
    State s;
    s.seen = c.seen;
    s.forcedDlaa = forcedDlaa.load();
    s.gameQuality = c.quality;
    s.width = c.width;
    s.height = c.height;
    s.outWidth = c.outWidth;
    s.outHeight = c.outHeight;
    // the preset slot NGX reads: DLAA's when the feature is DLAA, else the mode's (the override fills them all)
    const int slot = (s.forcedDlaa || c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_DLAA)) ? 0
                     : c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxQuality)         ? 1
                     : c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_Balanced)           ? 2
                     : c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxPerf)            ? 3
                     : c.quality == static_cast<int>(NVSDK_NGX_PerfQuality_Value_UltraPerformance)   ? 4
                                                                                                     : 5;
    s.eyePreset = eyePreset.load() > 0 ? eyePreset.load() : static_cast<int>(c.presets[slot]);
    s.focusPreset = focusPreset.load() > 0 ? focusPreset.load() : static_cast<int>(c.presets[0]);
    s.focusRunning = focusRunning.load();
    return s;
}

Feature* make(ID3D12GraphicsCommandList* list, unsigned width, unsigned height, int extraFlags, unsigned outWidth,
              unsigned outHeight, bool* overBudget) {
    if (overBudget) *overBudget = false;
    if (!outWidth || !outHeight) {
        outWidth = width;
        outHeight = height;
    }
    // The mode by both sizes (NGX refuses UltraQuality: the LMU work), DLAA at render = output; none (sizes no mode
    // takes: too small, or not one share both ways) never reaches NGX.
    const char* notMode = nullptr;
    const mv12::UpscalePair pair = mv12::upscale_pair(width, height, outWidth, outHeight, notMode);
    if (pair == mv12::UpscalePair::kNone) {
        static std::atomic<int> notModeLogged{0};
        if (notModeLogged.fetch_add(1) < 8)
            logf("focus dlss: our feature %ux%u -> %ux%u not made: %s (NGX not asked)", width, height, outWidth,
                 outHeight, notMode);
        return nullptr;
    }
    const int mode = pair == mv12::UpscalePair::kDlaa       ? static_cast<int>(NVSDK_NGX_PerfQuality_Value_DLAA)
                     : pair == mv12::UpscalePair::kQuality  ? static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxQuality)
                     : pair == mv12::UpscalePair::kBalanced ? static_cast<int>(NVSDK_NGX_PerfQuality_Value_Balanced)
                                                            : static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxPerf);
    if (!hooked.load())
        return nullptr;
    if (!creation_budget(1, "a focus feature", true, nullptr, pair == mv12::UpscalePair::kDlaa, true)) {  // (waits)
        if (overBudget) *overBudget = true;
        return nullptr;
    }
    const CreateInfo c = create_info();
    ID3D12Device* device = nullptr;
    uint64_t usedBefore = 0, budgetBytes = 0;
    if (list && SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device))) && !video_memory(device, usedBefore, budgetBytes))
        usedBefore = 0;
    auto* f = new Feature;
    life_enter();
    f->generation = generation.load();
    NVSDK_NGX_Result r = allocateFn(&f->bag);
    if (ok(r) && f->bag) {
        Bag* b = f->bag;
        b->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
        b->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
        b->Set(NVSDK_NGX_Parameter_Width, width);
        b->Set(NVSDK_NGX_Parameter_Height, height);
        b->Set(NVSDK_NGX_Parameter_OutWidth, outWidth);
        b->Set(NVSDK_NGX_Parameter_OutHeight, outHeight);
        // DLAA (render = output) or the mode by the ratio; the game's flags when its creation was seen, else HDR colour, reverse depth and
        // motion vectors at render size (ACE's targets: R11G11B10 linear, reverse-Z).
        b->Set(NVSDK_NGX_Parameter_PerfQualityValue, mode);
        const int flags = (c.seen ? c.flags
                                  : (NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
                                     NVSDK_NGX_DLSS_Feature_Flags_MVLowRes)) |
                          extraFlags;
        b->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        b->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 1);
        const int ownPreset = focusPreset.load();  // the focus views' preset override (0: the game's presets)
        for (int i = 0; i < 6; ++i) {
            if (ownPreset > 0)
                b->Set(kPresetKeys[i], static_cast<unsigned>(ownPreset));
            else if (c.presetSet[i])
                b->Set(kPresetKeys[i], c.presets[i]);
        }
        r = createOriginal(list, NVSDK_NGX_Feature_SuperSampling, b, &f->handle);
        uint64_t usedAfter = 0;
        if (usedBefore && video_memory(device, usedAfter, budgetBytes) && usedAfter > usedBefore)
            f->bytes = usedAfter - usedBefore;
        static std::atomic<int> refusedLogged{0};  // (a caller retrying a refused creation: the first few logged)
        const bool created = ok(r) && f->handle;
        if (created || refusedLogged.fetch_add(1) < 8)
            (created ? logd : logf)(
                "focus dlss: our feature %ux%u -> %ux%u (mode %d, flags 0x%x, preset %s%d, the game's creation %s): "
                "result 0x%08x",
                width, height, outWidth, outHeight, mode, flags, ownPreset > 0 ? "ours " : "the game's ",
                ownPreset > 0 ? ownPreset : static_cast<int>(c.presets[0]), c.seen ? "seen" : "not seen",
                static_cast<unsigned>(r));
    } else {
        static std::atomic<int> bagLogged{0};
        if (bagLogged.fetch_add(1) < 8)
            logf("focus dlss: NGX parameters not allocated (0x%08x)", static_cast<unsigned>(r));
    }
    life_leave();
    if (device) device->Release();
    if (!ok(r) || !f->handle) {
        release(f);
        return nullptr;
    }
    return f;
}

void release(Feature* f) {
    if (!f)
        return;
    // Not waited for: the replay probe releases under its focus.lock, and a shutdown holding lifeLock may reach that
    // lock through the queue hook. Held exclusively means a shutdown is under way, which frees this feature itself.
    if (lifeDepth == 0 && !TryAcquireSRWLockShared(&lifeLock)) {
        if (staleLogged.fetch_add(1) < 8)
            logd("focus dlss: a feature of ours dropped during NGX's shutdown, not released (NGX frees it)");
        delete f;
        return;
    }
    ++lifeDepth;
    if (f->generation != generation.load()) {  // NGX was shut down since: it freed the handle and the bag itself
        if (staleLogged.fetch_add(1) < 8)
            logd("focus dlss: a feature of ours from before NGX's shutdown is dropped, not released (NGX freed it)");
    } else if (releaseFn && destroyFn && !guarded_release(f->handle, f->bag)) {
        logf("focus dlss: NGX faulted releasing a feature of ours (handle %p): caught; the feature is left to NGX",
             static_cast<const void*>(f->handle));
    }
    life_leave();
    delete f;
}

bool alive(const Feature* f) { return f && f->generation == generation.load(); }
uint64_t lifetime() { return generation.load(); }
void set_release_observer(ReleaseObserver observer) { releaseObserver.store(observer); }
void set_after_evaluation(AfterEvaluation after) {
    afterEvaluation.store(after);
}
bool in_lifetime(uint64_t life, const std::function<void()>& run) {
    const LifeShared hold;
    if (life != generation.load())
        return false;
    run();
    return true;
}

void set_framegen_copies(bool on) { fgCopies.store(on); }
void set_framegen_glass(bool on) {
    if (fgGlass.exchange(on) != on)
        logf("ace framegen: the glass inputs' copies %s", on ? "on (ace_framegen_mask hands them, or framegen_glass_mode "
                                                               "holds the glass)"
                                                             : "off (nothing reads them: ace_framegen_mask without glass, "
                                                               "framegen_glass_mode 0)");
}

void set_framegen_opaque(ID3D12Resource* opaque) {
    AcquireSRWLockExclusive(&lock);
    ID3D12Resource* old = fgOpaque;
    const bool changed = old != opaque;
    if (changed) {
        if (opaque)
            opaque->AddRef();
        fgOpaque = opaque;
        if (old)  // (a copy recorded with it holds its own reference until its list is recorded)
            fgOld.push_back({old, evaluations.load() + 64});
    }
    ReleaseSRWLockExclusive(&lock);
    if (changed && opaque) {
        const D3D12_RESOURCE_DESC d = opaque->GetDesc();
        logf("ace framegen: the glass mask's opaque scene: the game's %s, %llux%u format %d, %u mips (mip 0 read)",
             name_of(opaque).c_str(), static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
             static_cast<unsigned>(d.MipLevels));
    }
}

bool framegen_copy(int eye, FramegenCopy& out) {
    if (eye < 0 || eye > 3 || !framegen_running())
        return false;
    AcquireSRWLockShared(&lock);
    const int i = fgLatest[eye];
    const bool have = i >= 0 && fgRing[eye][i].copy.motion;
    if (have)
        out = fgRing[eye][i].copy;
    ReleaseSRWLockShared(&lock);
    return have;
}

bool framegen_running() { return fgCopies.load() && !fgPaused.load() && create_info().seen; }

uint64_t framegen_copies_made() { return fgMade.load(); }

void set_eye_live(uint64_t packed) { eyeLiveState.store(packed, std::memory_order_relaxed); }
void set_eye_live_out(uint64_t packed) { eyeLiveOut.store(packed, std::memory_order_relaxed); }
void set_live_region(LiveRegionOf region) {
    liveRegionOf.store(region, std::memory_order_release);
}
LiveDlssStats live_dlss_stats() {
    LiveDlssStats st;
    st.evaluations = liveEvals.load();
    st.live = liveLive.load();
    st.corrected = liveCorrected.load();
    st.resets = liveResets.load();
    st.mvUv = liveMvUv.load();
    st.mvUnknown = liveMvUnknown.load();
    return st;
}

bool optimal_query(Feature* f, unsigned outW, unsigned outH, int quality, OptimalAnswer& a) {
    a = {};
    const LifeShared life;  // (a shutdown would free the bag)
    if (!f || !f->bag || f->generation != generation.load() || !optimalOriginal || !outW || !outH) return false;
    Bag* b = f->bag;
    const char* const uiKeys[] = {NVSDK_NGX_Parameter_Width,
                                  NVSDK_NGX_Parameter_Height,
                                  NVSDK_NGX_Parameter_OutWidth,
                                  NVSDK_NGX_Parameter_OutHeight,
                                  NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width,
                                  NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height,
                                  NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width,
                                  NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height};
    // Only the keys set before the call are put back (Get says whether one is). NGX's bag can't remove a key, so one
    // the call set for the first time (the dynamic range, RTXValue, Sharpness: answers, never read by an evaluation)
    // keeps the query's value.
    unsigned saved[8] = {};
    bool had[8] = {};
    for (int i = 0; i < 8; ++i) had[i] = ok(b->Get(uiKeys[i], &saved[i]));
    bool hadQuality = false, hadRtx = false, hadSharp = false;
    const int savedQuality = get_i(b, NVSDK_NGX_Parameter_PerfQualityValue, &hadQuality),
              savedRtx = get_i(b, NVSDK_NGX_Parameter_RTXValue, &hadRtx);
    const float savedSharp = get_f(b, NVSDK_NGX_Parameter_Sharpness, &hadSharp);
    b->Set(NVSDK_NGX_Parameter_Width, outW);
    b->Set(NVSDK_NGX_Parameter_Height, outH);
    b->Set(NVSDK_NGX_Parameter_PerfQualityValue, quality);
    b->Set(NVSDK_NGX_Parameter_RTXValue, 0);
    const NVSDK_NGX_Result r = optimalOriginal(b);  // (NGX's own, not our detour)
    a.result = static_cast<int>(r);
    if (ok(r)) {
        a.w = get_ui(b, NVSDK_NGX_Parameter_OutWidth), a.h = get_ui(b, NVSDK_NGX_Parameter_OutHeight);
        a.maxW = get_ui(b, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width);
        a.maxH = get_ui(b, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height);
        a.minW = get_ui(b, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width);
        a.minH = get_ui(b, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height);
    }
    for (int i = 0; i < 8; ++i)
        if (had[i]) b->Set(uiKeys[i], saved[i]);
    if (hadQuality) b->Set(NVSDK_NGX_Parameter_PerfQualityValue, savedQuality);
    if (hadRtx) b->Set(NVSDK_NGX_Parameter_RTXValue, savedRtx);
    if (hadSharp) b->Set(NVSDK_NGX_Parameter_Sharpness, savedSharp);
    return ok(r);
}
bool evaluate(ID3D12GraphicsCommandList* list, Feature* f, const Inputs& in) {
    // held from the generation check to the end of the evaluation: a shutdown in between would free the bag and handle
    const LifeShared life;
    if (!f || !f->bag || !f->handle || f->generation != generation.load())
        return false;
    Bag* b = f->bag;
    b->Set(NVSDK_NGX_Parameter_Color, in.color);
    b->Set(NVSDK_NGX_Parameter_Output, in.output);
    b->Set(NVSDK_NGX_Parameter_Depth, in.depth);
    b->Set(NVSDK_NGX_Parameter_MotionVectors, in.motion);
    b->Set(NVSDK_NGX_Parameter_ExposureTexture, in.exposure);
    b->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, in.jitter[0]);
    b->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, in.jitter[1]);
    b->Set(NVSDK_NGX_Parameter_MV_Scale_X, in.motionScale[0]);
    b->Set(NVSDK_NGX_Parameter_MV_Scale_Y, in.motionScale[1]);
    b->Set(NVSDK_NGX_Parameter_Reset, in.reset ? 1 : 0);
    for (const char* k : {NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X,
                          NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X})
        b->Set(k, in.base[0]);
    b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, in.ownOutBase ? in.outBase[0] : in.base[0]);
    b->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, in.ownOutBase ? in.outBase[1] : in.base[1]);
    for (const char* k : {NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y,
                          NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y})
        b->Set(k, in.base[1]);
    b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, in.width);
    b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, in.height);
    if (in.game) {
        if (in.game->hasPreExposure)
            b->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, in.game->preExposure);
        if (in.game->hasExposureScale)
            b->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, in.game->exposureScale);
        b->Set(NVSDK_NGX_Parameter_Sharpness, in.game->sharpness);
        if (in.game->hasFrameTime)
            b->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, in.game->frameTime);
    }
    const NVSDK_NGX_Result r = evaluateOriginal(list, f->handle, b, nullptr);
    static std::atomic<int> failures{0};
    if (!ok(r) && failures.fetch_add(1) < 3)
        logf("focus dlss: our evaluation refused: 0x%08x", static_cast<unsigned>(r));
    return ok(r);
}

#endif

}  // namespace simqvfr::focus_ngx
