// The NGX focus DLSS (src/probe/focus_ngx/): NGX's D3D12 exports detoured (create, evaluate, release, shutdown, the
// optimal-settings query), what the game's calls carry, and the settings the other parts read. Without NGX: no-ops.

#include "../focus_ngx.h"
#include "state.h"

#include <windows.h>
#include <dxgi1_4.h>

#include <atomic>
#include <cstdio>
#include <cmath>
#include <mutex>
#include <algorithm>
#include <utility>
#include <string>
#include <vector>

#include "../../engine/code_patch.h"
#include "../../log.h"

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

using ShutdownFn = NVSDK_NGX_Result (*)();
using Shutdown1Fn = NVSDK_NGX_Result (*)(ID3D12Device*);
ShutdownFn shutdownOriginal = nullptr;
Shutdown1Fn shutdown1Original = nullptr;
ReleaseFn releaseOriginal = nullptr;  // the game's releases, seen
std::atomic<ReleaseObserver> releaseObserver{nullptr};
std::atomic<AfterEvaluation> afterEvaluation{nullptr};
bool tried = false;
CreateInfo made;
EyeEval eyes[2];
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
std::atomic<float> jitterX{1.0f};        // set_options
// From a release of the game's (its settings menu, a rebuild) to its next DLSS feature: the right eye as the game gave it.
std::atomic<bool> ownPaused{false};
std::atomic<bool> peripheryDlaa{false};  // set_options
using ParametersFn = NVSDK_NGX_Result (*)(Bag**);
ParametersFn capabilityOriginal = nullptr;
std::atomic<bool> optimalHooked{false};
std::atomic<int> optimalLogged{0};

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

// Live eyes with the game's own DLSS (set_live_region): each eye's last evaluated region, and the counts.
std::atomic<LiveRegionOf> liveRegionOf{nullptr};
SRWLOCK liveSeenLock = SRWLOCK_INIT;
live_dlss::EyeSeen liveSeen[2];  // (under liveSeenLock)
std::atomic<uint64_t> liveEvals{0}, liveLive{0}, liveCorrected{0}, liveResets{0}, liveMvUv{0}, liveMvUnknown{0};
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

}  // namespace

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

namespace focus_ngx_impl {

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

}  // namespace focus_ngx_impl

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

void set_release_observer(ReleaseObserver observer) { releaseObserver.store(observer); }
void set_after_evaluation(AfterEvaluation after) {
    afterEvaluation.store(after);
}

#endif

}  // namespace simqvfr::focus_ngx
