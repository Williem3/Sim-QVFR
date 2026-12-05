#include "periphery_dlaa.h"
#include "engine/d3d11_copy_guard.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <string_view>
#include <unordered_map>
#include <winternl.h>

#include "../../engine/code_patch.h"
#include "../../engine/context_hooks.h"
#include "../../engine/ngx_common.h"
#include "../../log.h"
#include "notices.h"
#include "views.h"

#if defined(SIM_QVFR_NGX)
#include <nvsdk_ngx_params.h>
#endif

namespace acc {
namespace {

std::atomic<bool> enabled{false};
std::atomic<uint64_t> queries{0}, forced{0}, featuresMade{0}, featuresDlaa{0};
std::atomic<unsigned> lastTarget[2], lastRender[2];
thread_local int ownDepth = 0;
thread_local int evalDepth = 0;
std::atomic<uint64_t> sequenceNow{0};
std::atomic<uint64_t> eyeSequence[2] = {0, 0};
std::atomic<unsigned> featureOut[2];  // the last feature ACC made: its output size
SRWLOCK evalLock = SRWLOCK_INIT;
PeripheryDlaaEval lastEval, prevEval;

}  // namespace

PeripheryDlaaOwnScope::PeripheryDlaaOwnScope() { ++ownDepth; }
PeripheryDlaaOwnScope::~PeripheryDlaaOwnScope() { --ownDepth; }

uint64_t periphery_dlaa_sequence() { return sequenceNow.load(std::memory_order_relaxed); }
uint64_t periphery_dlaa_eye_sequence(int eye) { return eyeSequence[eye ? 1 : 0].load(std::memory_order_relaxed); }
bool periphery_dlaa_in_eval() { return evalDepth > 0; }

namespace {
std::atomic<unsigned> cutW{0}, cutH{0}, cutRightX{0};
std::atomic<unsigned> cutLogged{0}, cutMvLogged{0}, cutBasesLogged{0};
std::atomic<unsigned> cutResetKey[2] = {0, 0};  // each eye's cut size at its last evaluation (a change resets DLSS)
}  // namespace
std::atomic<PeripheryDlaaWatch> evalWatch{nullptr};
namespace {
std::atomic<bool> captureArmed{false};
}  // namespace
void periphery_dlaa_capture_arm() { captureArmed = true; }


void periphery_dlaa_set_watch(PeripheryDlaaWatch watch) { evalWatch = watch; }
void periphery_dlaa_set_cut(unsigned w, unsigned h, unsigned rightX) {
    cutW = w;
    cutH = h;
    cutRightX = rightX;
}

namespace {
const void* recentOutputs[16] = {};
unsigned recentNext = 0;
}  // namespace

bool periphery_dlaa_is_output(const void* resource) {
    if (!resource)
        return false;
    AcquireSRWLockShared(&evalLock);
    bool found = false;
    for (const void* r : recentOutputs)
        found = found || r == resource;
    ReleaseSRWLockShared(&evalLock);
    return found;
}

void periphery_dlaa_last_two(PeripheryDlaaEval (&two)[2]) {
    AcquireSRWLockShared(&evalLock);
    two[0] = prevEval;
    two[1] = lastEval;
    ReleaseSRWLockShared(&evalLock);
}

PeripheryDlaaEval periphery_dlaa_last_eval() {
    AcquireSRWLockShared(&evalLock);
    const PeripheryDlaaEval e = lastEval;
    ReleaseSRWLockShared(&evalLock);
    return e;
}

std::atomic<int> answerMode{1};
void periphery_dlaa_mode(int mode) { answerMode = mode; }
// Four views (periphery_dlaa_four_views)
std::atomic<bool> fourViews{false};
std::atomic<int> fourEyePreset{0}, fourFocusPreset{0};
std::atomic<unsigned> fourLogged{0};
// periphery_dlaa_dll_folder (set before the watch, read at NGX's init)
std::wstring dllFolder;
void periphery_dlaa_dll_folder(const wchar_t* folder) { dllFolder = folder ? folder : L""; }
// A piece four views' DLSS needs didn't come up (a hook refused, the query never answered): logged and the headset
// told once, and Sim-QVFR's part off for the launch (the features as ACC makes them, the focus views at UE's size): never
// something else run quietly in its place.
std::atomic<bool> fourFailed{false};
void four_views_failed(const char* what, const char* why) {
    if (!fourViews.load() || fourFailed.exchange(true))
        return;
    fourViews = false;
    views_set_focus_render(0);
    simqvfr::logf("acc four views dlss: NOT STARTED: %s (%s): ACC's own DLSS runs every view as its menu sets it; Sim-QVFR's "
                  "DLAA and focus DLSS are off this launch", what, why);
    notice(kNoticeDlssNotStarted, kNoticeDlssNotStartedLine, 10000);
    simqvfr::logf("report: ACC: Sim-QVFR's DLSS did NOT start (%s): ACC's own DLSS ran", what);
}
bool periphery_dlaa_four_views_failed() { return fourFailed.load(); }

void periphery_dlaa_four_views(bool on, int eyePreset, int focusPreset) {
    fourEyePreset = eyePreset;
    fourFocusPreset = focusPreset;
    if (fourViews.exchange(on) != on || on)
        simqvfr::logf("acc four views dlss: %s (eye preset %d, focus preset %d; the next features ACC makes)",
                      on ? "Sim-QVFR's DLAA on the eyes and DLSS on the focus views" : "off: ACC's features as it makes them",
                      eyePreset, focusPreset);
}
// R2's room (option B, 2026-11-26): ACC's render size answered this many percent of its output (0 or 100: the
// output), so UE makes its targets before its DLSS that much larger on both axes (probe 2026-11-26 02:47: at 170%
// eyes 2205x1772 in 4416x1772 targets for a 1297x1042 output, the output and the post chain unchanged). The cut
// (api_focus.cpp) draws the eyes at their output size in the corner; the rest is room for the focus views. ACC's
// feature is made at render = output (DLAA) and its evaluations read the corner (periphery_dlaa_set_cut).
std::atomic<int> roomPercent{0};
void periphery_dlaa_room_probe(int percent) { roomPercent = percent; }
int periphery_dlaa_room() { return roomPercent.load(); }

void periphery_dlaa_answer(bool on, unsigned w, unsigned h, unsigned& rw, unsigned& rh, int mode) {
    // Mode 1: exactly the output, NGX's own minimum kept (the 10:56 run answered every bound at 100% and ACC's DLSS
    // didn't run at all; whether it was the minimum is what mode 1 tests). Mode 2: one part in a thousand under it (DLSS
    // runs, but ACC's eyes are then one pixel smaller than its output: 1556x1249 for 1557x1250, 2026-11-24 11:17).
    if (on && w > 16 && h > 16 && rw && rh) {
        const unsigned aw = mode == 2 ? w - (w + 999) / 1000 : w, ah = mode == 2 ? h - (h + 999) / 1000 : h;
        if (rw < aw || rh < ah) {
            rw = aw;
            rh = ah;
        }
    }
}

void periphery_dlaa_set(bool on) {
    if (enabled.exchange(on) != on)
        simqvfr::logf("acc periphery dlaa: %s (the next query or feature ACC makes)", on ? "on" : "off");
}

#if !defined(SIM_QVFR_NGX)

bool periphery_dlaa_install(bool on) {
    enabled = on;
    return false;
}
bool periphery_dlaa_watch(bool on) {
    enabled = on;
    return false;
}
PeripheryDlaaTotals periphery_dlaa_totals() { return {}; }

#else

namespace {

using Bag = NVSDK_NGX_Parameter;
using BagFn = NVSDK_NGX_Result (*)(Bag**);
using CreateFn = NVSDK_NGX_Result (*)(ID3D11DeviceContext*, NVSDK_NGX_Feature, Bag*, NVSDK_NGX_Handle**);
using OptimalFn = NVSDK_NGX_Result(NVSDK_CONV*)(Bag*);
using EvaluateFn = NVSDK_NGX_Result (*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, const Bag*, void*);
EvaluateFn evaluateOriginal = nullptr;
std::atomic<uint64_t> evaluations{0};

std::atomic<bool> installed{false}, callbackHooked{false};
bool tried = false;
SRWLOCK lock = SRWLOCK_INIT;
BagFn capabilityOriginal = nullptr, allocateOriginal = nullptr;
using DestroyFn = NVSDK_NGX_Result (*)(Bag*);
DestroyFn destroyFn = nullptr;
CreateFn createOriginal = nullptr;
OptimalFn optimalOriginal = nullptr;
std::atomic<unsigned> logged{0};

bool ok(NVSDK_NGX_Result r) { return simqvfr::ngx_succeeded(static_cast<unsigned>(r)); }
unsigned get_ui(const Bag* b, const char* k) {
    unsigned v = 0;
    return ok(b->Get(k, &v)) ? v : 0;
}
int get_i(const Bag* b, const char* k) {
    int v = 0;
    return ok(b->Get(k, &v)) ? v : 0;
}

// ACC's NGX init (its UE plugin's NGX library, rel_1_6, AC2 0x32840d0 / 0x3284204): it copies its
// NVSDK_NGX_FeatureCommonInfo (0x28 bytes: the DLL path list, internal data, logging) to its stack and passes that
// copy last: Init_Ext(app id, data path, device, SDK version, info), Init_ProjectID(project id, engine type, engine
// version, data path, device, SDK version, info). The copy handed on here: our folder first, ACC's paths after it.
using InitExtFn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D11Device*, int,
                                                const NVSDK_NGX_FeatureCommonInfo*);
using InitProjectFn = NVSDK_NGX_Result(NVSDK_CONV*)(const char*, int, const char*, const wchar_t*, ID3D11Device*, int,
                                                    const NVSDK_NGX_FeatureCommonInfo*);
InitExtFn initExtOriginal = nullptr;
InitProjectFn initProjectOriginal = nullptr;
bool readable(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                                                        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
        return false;
    return static_cast<const char*>(p) + n <= static_cast<const char*>(mbi.BaseAddress) + mbi.RegionSize;
}
// `in` with dllFolder first in its path list (`out`, `paths` kept alive through the call); `in` itself when off or when
// `in` doesn't look like ACC's (unreadable, a path list past 16): logged once either way, with what was passed
const NVSDK_NGX_FeatureCommonInfo* with_our_folder(const char* call, int version, const NVSDK_NGX_FeatureCommonInfo* in,
                                                   NVSDK_NGX_FeatureCommonInfo& out, std::vector<const wchar_t*>& paths) {
    static std::atomic<bool> initLogged{false};
    if (dllFolder.empty() || ownDepth)
        return in;
    if (in && (!readable(in, sizeof(*in)) || in->PathListInfo.Length > 16 ||
               (in->PathListInfo.Length && !readable(in->PathListInfo.Path, in->PathListInfo.Length * sizeof(void*))))) {
        if (!initLogged.exchange(true))
            simqvfr::logf("acc four views dlss: NGX init (%s, SDK version 0x%x): ACC's feature info isn't readable as "
                          "expected: passed as it is (ACC's own DLSS DLL)", call, version);
        return in;
    }
    out = in ? *in : NVSDK_NGX_FeatureCommonInfo{};
    paths.clear();
    paths.push_back(dllFolder.c_str());
    std::wstring theirs;
    for (unsigned i = 0; in && i < in->PathListInfo.Length; ++i) {
        const wchar_t* p = in->PathListInfo.Path[i];
        if (!p)
            continue;
        paths.push_back(p);
        theirs += (theirs.empty() ? L"" : L"; ") + std::wstring(p);
    }
    out.PathListInfo.Path = paths.data();
    out.PathListInfo.Length = static_cast<unsigned>(paths.size());
    if (!initLogged.exchange(true))
        simqvfr::logf("acc four views dlss: NGX init (%s, SDK version 0x%x): the DLSS DLL looked for in %ls first, then "
                      "ACC's own path%s: %ls", call, version, dllFolder.c_str(), paths.size() > 2 ? "s" : "",
                      theirs.empty() ? L"(none given)" : theirs.c_str());
    return &out;
}
void log_init(const char* call, NVSDK_NGX_Result r) {
    static std::atomic<unsigned> n{0};
    if (n.fetch_add(1) < 4)
        simqvfr::logf("acc four views dlss: NGX init (%s) answered 0x%08x%s", call, static_cast<unsigned>(r),
                      ok(r) ? "" : " -- FAILED (ACC's DLSS then off: every view at its size with TAA)");
}
NVSDK_NGX_Result NVSDK_CONV initExtHook(unsigned long long app, const wchar_t* data, ID3D11Device* device, int version,
                                        const NVSDK_NGX_FeatureCommonInfo* info) {
    NVSDK_NGX_FeatureCommonInfo copy{};
    std::vector<const wchar_t*> paths;
    const NVSDK_NGX_Result r = initExtOriginal(app, data, device, version, with_our_folder("Init_Ext", version, info, copy, paths));
    log_init("Init_Ext", r);
    return r;
}
NVSDK_NGX_Result NVSDK_CONV initProjectHook(const char* project, int engine, const char* engineVersion, const wchar_t* data,
                                            ID3D11Device* device, int version, const NVSDK_NGX_FeatureCommonInfo* info) {
    NVSDK_NGX_FeatureCommonInfo copy{};
    std::vector<const wchar_t*> paths;
    const NVSDK_NGX_Result r = initProjectOriginal(project, engine, engineVersion, data, device, version,
                                                   with_our_folder("Init_ProjectID", version, info, copy, paths));
    log_init("Init_ProjectID", r);
    return r;
}

// The query: ACC's render size for its mode. Answered render = output (every dynamic bound too) while on.
NVSDK_NGX_Result NVSDK_CONV optimalHook(Bag* p) {
    const NVSDK_NGX_Result r = optimalOriginal(p);
    if (!p || !ok(r) || ownDepth)
        return r;
    const unsigned w = get_ui(p, NVSDK_NGX_Parameter_Width), h = get_ui(p, NVSDK_NGX_Parameter_Height);
    const unsigned ow = get_ui(p, NVSDK_NGX_Parameter_OutWidth), oh = get_ui(p, NVSDK_NGX_Parameter_OutHeight);
    unsigned rw = ow, rh = oh;
    const bool on = enabled.load();
    periphery_dlaa_answer(on, w, h, rw, rh, answerMode.load());
    if (const int room = roomPercent.load(); on && room > 100 && rw && rh) {
        rw = static_cast<unsigned>(static_cast<uint64_t>(w) * room / 100);
        rh = static_cast<unsigned>(static_cast<uint64_t>(h) * room / 100);
    }
    const bool force = rw != ow || rh != oh;
    queries.fetch_add(1);
    lastTarget[0] = w;
    lastTarget[1] = h;
    lastRender[0] = rw;
    lastRender[1] = rh;
    if (logged.fetch_add(1) < 16)
        simqvfr::logf("acc periphery dlaa: ACC asked NGX's optimal settings: output %ux%u, quality %d -> render %ux%u; "
                      "answered %ux%u%s", w, h, get_i(p, NVSDK_NGX_Parameter_PerfQualityValue), ow, oh, rw, rh,
                      force ? " (DLAA)" : "");
    if (force) {
        forced.fetch_add(1);
        p->Set(NVSDK_NGX_Parameter_OutWidth, rw);
        p->Set(NVSDK_NGX_Parameter_OutHeight, rh);
        p->Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, std::max(w, rw));
        p->Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, std::max(h, rh));
    }
    return r;
}

// A bag NGX hands out: the query's callback it carries, detoured once (one nvngx_dlss.dll in the process).
// The query's callback, answered by ours: swapped in each parameter bag NGX hands out (capability, allocate, get
// parameters), the bag's own pointer, no code patched. Run 2b's step A (2026-12-05) lost the inline detour of it to
// MH_ERROR_MEMORY_ALLOC (no free page within 2 GB of nvngx_dlss.dll, where it loaded that launch) and ran at ACC's own
// Quality without a word; a pointer swap can't fail that way.
std::atomic<unsigned> swaps{0};
std::atomic<bool> otherCallbackLogged{false};
void hook_callback(Bag* bag) {
    if (!bag)
        return;
    void* callback = nullptr;
    if (!ok(bag->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback)) || !callback ||
        callback == reinterpret_cast<void*>(&optimalHook))
        return;
    if (!optimalOriginal) {
        optimalOriginal = reinterpret_cast<OptimalFn>(callback);
    } else if (reinterpret_cast<void*>(optimalOriginal) != callback) {
        if (!otherCallbackLogged.exchange(true))
            simqvfr::logf("acc periphery dlaa: a parameter bag with another optimal-settings callback %p (ours answers for "
                          "%p): that bag left as it is", callback, reinterpret_cast<void*>(optimalOriginal));
        return;
    }
    bag->Set(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, reinterpret_cast<void*>(&optimalHook));
    void* now = nullptr;
    bag->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &now);
    if (now != reinterpret_cast<void*>(&optimalHook)) {
        simqvfr::logf("acc periphery dlaa: NGX's parameter bag %p kept its optimal-settings callback (the swap didn't take)",
                      static_cast<void*>(bag));
        return;
    }
    callbackHooked = true;
    if (swaps.fetch_add(1) < 4)
        simqvfr::logf("acc periphery dlaa: NGX's DLSS optimal-settings query answered by ours: its callback %p swapped in "
                      "the parameter bag %p (no code patched)", callback, static_cast<void*>(bag));
}
// ACC got its bags before the hooks (a late install): its bags can't be reached, so the callback itself is detoured
// (MinHook), loudly refused when it can't be.
void hook_callback_inline(Bag* bag) {
    void* callback = nullptr;
    if (!bag || callbackHooked.load() || !ok(bag->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback)) ||
        !callback || callback == reinterpret_cast<void*>(&optimalHook))
        return;
    int s = simqvfr::hook_create(callback, reinterpret_cast<void*>(&optimalHook), reinterpret_cast<void**>(&optimalOriginal));
    if (s == simqvfr::kHookOk)
        s = simqvfr::hook_enable(callback);
    callbackHooked = s == simqvfr::kHookOk;
    simqvfr::logf("acc periphery dlaa: NGX's DLSS optimal-settings query %s (late: ACC had its bags before the hooks)",
                  s == simqvfr::kHookOk ? "detoured" : simqvfr::hook_status_name(s));
    if (s != simqvfr::kHookOk)
        four_views_failed("the optimal-settings query couldn't be answered", simqvfr::hook_status_name(s));
}

NVSDK_NGX_Result capabilityHook(Bag** out) {
    const NVSDK_NGX_Result r = capabilityOriginal(out);
    if (ok(r) && out)
        hook_callback(*out);
    return r;
}

NVSDK_NGX_Result allocateHook(Bag** out) {
    const NVSDK_NGX_Result r = allocateOriginal(out);
    if (ok(r) && out)
        hook_callback(*out);
    return r;
}
BagFn getParametersOriginal = nullptr;  // (the older NVSDK_NGX_D3D11_GetParameters: its bag swapped as well)
NVSDK_NGX_Result getParametersHook(Bag** out) {
    const NVSDK_NGX_Result r = getParametersOriginal(out);
    if (ok(r) && out)
        hook_callback(*out);
    return r;
}

// ---- Four views' features, remade by us for a live preset (periphery_dlaa_four_views) ----
// Each feature ACC makes: its role, the preset it was made with, the creation parameters, and our replacement handle once
// a new preset remade it (ACC keeps calling with its own handle: evaluate goes to ours, release frees ours). Render
// thread only (ACC creates, evaluates and releases there); a lock anyway.
using ReleaseFn = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);
ReleaseFn releaseOriginal = nullptr;
struct FourFeature {
    DlssFeatureRole role = DlssFeatureRole::Unknown;
    unsigned preset = 0;  // the preset hint it was made with (0: NGX's default)
    unsigned w = 0, h = 0, ow = 0, oh = 0, nodeCreate = 1, nodeVisible = 1;
    int quality = 2, flags = 0, subrects = 0;
    NVSDK_NGX_Handle* ours = nullptr;  // our replacement (ACC's own released then)
};
SRWLOCK featureLock = SRWLOCK_INIT;
std::unordered_map<const NVSDK_NGX_Handle*, FourFeature> fourFeatures;
std::atomic<uint64_t> remade{0}, remadeFailed{0};
unsigned wanted_preset(DlssFeatureRole role) {
    const int p = role == DlssFeatureRole::Eye ? fourEyePreset.load() : fourFocusPreset.load();
    return p > 0 ? static_cast<unsigned>(p) : 0;
}
// Before evaluate: the handle to evaluate (ours if remade). A feature whose preset isn't the one asked now is remade with
// it from the parameters ACC made it with (set on the bag ACC evaluates with, then put back), its history reset once.
const NVSDK_NGX_Handle* four_views_handle(ID3D11DeviceContext* c, const NVSDK_NGX_Handle* h, Bag* bag) {
    AcquireSRWLockExclusive(&featureLock);
    const auto it = fourFeatures.find(h);
    if (it == fourFeatures.end() || !fourViews.load() || !releaseOriginal) {
        const NVSDK_NGX_Handle* use = it != fourFeatures.end() && it->second.ours ? it->second.ours : h;
        ReleaseSRWLockExclusive(&featureLock);
        return use;
    }
    FourFeature& f = it->second;
    const unsigned want = wanted_preset(f.role);
    if (want == f.preset || f.role == DlssFeatureRole::Unknown) {
        const NVSDK_NGX_Handle* use = f.ours ? f.ours : h;
        ReleaseSRWLockExclusive(&featureLock);
        return use;
    }
    // The creation parameters on the bag, the evaluation's kept to put back
    const unsigned keepW = get_ui(bag, NVSDK_NGX_Parameter_Width), keepH = get_ui(bag, NVSDK_NGX_Parameter_Height);
    const unsigned keepOW = get_ui(bag, NVSDK_NGX_Parameter_OutWidth), keepOH = get_ui(bag, NVSDK_NGX_Parameter_OutHeight);
    bag->Set(NVSDK_NGX_Parameter_Width, f.w);
    bag->Set(NVSDK_NGX_Parameter_Height, f.h);
    bag->Set(NVSDK_NGX_Parameter_OutWidth, f.ow);
    bag->Set(NVSDK_NGX_Parameter_OutHeight, f.oh);
    bag->Set(NVSDK_NGX_Parameter_PerfQualityValue, f.quality);
    bag->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, f.flags);
    bag->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, f.subrects);
    bag->Set(NVSDK_NGX_Parameter_CreationNodeMask, f.nodeCreate);
    bag->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, f.nodeVisible);
    bag->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, want);
    bag->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, want);
    NVSDK_NGX_Handle* fresh = nullptr;
    const NVSDK_NGX_Result r = createOriginal(c, NVSDK_NGX_Feature_SuperSampling, bag, &fresh);
    bag->Set(NVSDK_NGX_Parameter_Width, keepW);
    bag->Set(NVSDK_NGX_Parameter_Height, keepH);
    bag->Set(NVSDK_NGX_Parameter_OutWidth, keepOW);
    bag->Set(NVSDK_NGX_Parameter_OutHeight, keepOH);
    const char* roleName = f.role == DlssFeatureRole::Eye ? "an eye" : "a focus view";
    if (!ok(r) || !fresh) {
        remadeFailed.fetch_add(1);
        simqvfr::logf("acc four views dlss: remaking the feature for %s with preset %u: NGX 0x%08x -- REFUSED: it keeps preset "
                      "%u", roleName, want, static_cast<unsigned>(r), f.preset);
        f.preset = want;  // (not tried again every frame)
        const NVSDK_NGX_Handle* use = f.ours ? f.ours : h;
        ReleaseSRWLockExclusive(&featureLock);
        return use;
    }
    // The old one goes: ours if already remade, else ACC's own (ACC's handle stays only as the key)
    releaseOriginal(f.ours ? f.ours : const_cast<NVSDK_NGX_Handle*>(h));
    simqvfr::logf("acc four views dlss: the feature for %s remade with preset %u (was %u), render %ux%u -> output %ux%u; its "
                  "history starts again", roleName, want, f.preset, f.w, f.h, f.ow, f.oh);
    f.ours = fresh;
    f.preset = want;
    remade.fetch_add(1);
    bag->Set(NVSDK_NGX_Parameter_Reset, 1);
    ReleaseSRWLockExclusive(&featureLock);
    return fresh;
}
NVSDK_NGX_Result releaseHook(NVSDK_NGX_Handle* h) {
    AcquireSRWLockExclusive(&featureLock);
    const auto it = fourFeatures.find(h);
    if (it != fourFeatures.end()) {
        NVSDK_NGX_Handle* ours = it->second.ours;
        fourFeatures.erase(it);
        ReleaseSRWLockExclusive(&featureLock);
        if (ours)
            return releaseOriginal(ours);  // (ACC's own went when ours replaced it)
        return releaseOriginal(h);
    }
    ReleaseSRWLockExclusive(&featureLock);
    return releaseOriginal(h);
}

// ACC's features: one rendered at its output size is made with DLAA's quality value (its preset then DLAA's).
// The nvngx_dlss.dll loaded in ACC's process (the one its DLSS runs): its path and file version from its own version
// resource (no version.dll needed), logged once at the first feature. NGX's render presets (the hints) came with DLSS
// 3.1: an older DLL (ACC ships 2.2.15) runs its own model whatever preset is hinted.
std::atomic<bool> dllLogged{false};
void log_dlss_dll() {
    if (dllLogged.exchange(true))
        return;
    const HMODULE dll = GetModuleHandleW(L"nvngx_dlss.dll");
    wchar_t path[MAX_PATH] = {};
    if (!dll || !GetModuleFileNameW(dll, path, MAX_PATH)) {
        simqvfr::log_line("acc four views dlss: no nvngx_dlss.dll loaded in ACC's process at its first feature");
        return;
    }
    unsigned v[4] = {};
    bool have = false;
    if (HRSRC res = FindResourceW(dll, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16)))  // VS_VERSION_INFO, RT_VERSION
        if (HGLOBAL h = LoadResource(dll, res)) {
            const auto* p = static_cast<const unsigned char*>(LockResource(h));
            const DWORD n = SizeofResource(dll, res);
            for (DWORD i = 0; p && i + 52 <= n && !have; i += 4) {
                DWORD sig = 0;
                std::memcpy(&sig, p + i, 4);
                if (sig != 0xFEEF04BD)
                    continue;
                DWORD ms = 0, ls = 0;  // VS_FIXEDFILEINFO dwFileVersionMS / LS
                std::memcpy(&ms, p + i + 8, 4);
                std::memcpy(&ls, p + i + 12, 4);
                v[0] = ms >> 16, v[1] = ms & 0xffff, v[2] = ls >> 16, v[3] = ls & 0xffff;
                have = true;
            }
        }
    const bool presets = have && (v[0] > 3 || (v[0] == 3 && v[1] >= 1));
    simqvfr::logf("acc four views dlss: ACC's DLSS runs %ls, version %s%u.%u.%u.%u: %s", path, have ? "" : "unknown ",
                  v[0], v[1], v[2], v[3],
                  presets ? "NGX's presets apply (3.1 or newer)"
                          : "this DLL has no render presets (they came with 3.1): the eye and focus preset hints do nothing, "
                            "its own model runs every view");
}

// Four views: each feature by its role (periphery_dlaa_four_views); NGX's answer logged, a refused focus feature's views
// back to UE's size.
NVSDK_NGX_Result create_four_views(ID3D11DeviceContext* c, NVSDK_NGX_Feature feature, Bag* bag, NVSDK_NGX_Handle** out) {
    const unsigned ow = get_ui(bag, NVSDK_NGX_Parameter_OutWidth), oh = get_ui(bag, NVSDK_NGX_Parameter_OutHeight);
    const unsigned w = get_ui(bag, NVSDK_NGX_Parameter_Width), h = get_ui(bag, NVSDK_NGX_Parameter_Height);
    const int quality = get_i(bag, NVSDK_NGX_Parameter_PerfQualityValue);
    int eyeRect[4] = {}, focusRect[4] = {};
    views_output_rect(0, eyeRect);
    views_output_rect(2, focusRect);
    const int eyeOut[2] = {eyeRect[2], eyeRect[3]}, focusOut[2] = {focusRect[2], focusRect[3]};
    const DlssFeatureRole role = dlss_feature_role(w, h, ow, oh, eyeOut, focusOut);
    const DlssFeatureMake m = dlss_feature_make(role, w, h, ow, oh, fourEyePreset.load(), fourFocusPreset.load());
    if (m.change) {
        bag->Set(NVSDK_NGX_Parameter_PerfQualityValue, m.quality);
        if (m.preset) {
            bag->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, m.preset);
            bag->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, m.preset);
        }
    }
    featuresMade.fetch_add(1);
    featuresDlaa.fetch_add(m.dlaa ? 1 : 0);
    if (!callbackHooked.load())  // (the query never reached ours: the family isn't at 1.0, the eyes aren't DLAA)
        four_views_failed("ACC's DLSS asked its render size before Sim-QVFR could answer it", "no parameter bag swapped");
    const NVSDK_NGX_Result r = createOriginal(c, feature, bag, out);
    log_dlss_dll();  // (loaded by now: the feature's creation loads it)
    if (ok(r) && out && *out) {
        FourFeature f;
        f.role = role;
        f.preset = m.change ? m.preset : 0;
        f.w = w;
        f.h = h;
        f.ow = ow;
        f.oh = oh;
        f.quality = m.change ? m.quality : quality;
        f.flags = get_i(bag, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags);
        f.subrects = get_i(bag, NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects);
        f.nodeCreate = get_ui(bag, NVSDK_NGX_Parameter_CreationNodeMask);
        f.nodeVisible = get_ui(bag, NVSDK_NGX_Parameter_VisibilityNodeMask);
        if (!f.nodeCreate)
            f.nodeCreate = 1;
        if (!f.nodeVisible)
            f.nodeVisible = 1;
        AcquireSRWLockExclusive(&featureLock);
        fourFeatures[*out] = f;
        ReleaseSRWLockExclusive(&featureLock);
    }
    const char* roleName = role == DlssFeatureRole::Eye ? "an eye" : role == DlssFeatureRole::Focus ? "a focus view" : "an unknown view";
    if (fourLogged.fetch_add(1) < 64 || !ok(r))
        simqvfr::logf("acc four views dlss: feature for %s: render %ux%u -> output %ux%u, %s, quality %d -> %d, preset %u%s; "
                      "NGX 0x%08x%s",
                      roleName, w, h, ow, oh,
                      !m.change ? "left as ACC made it" : m.dlaa ? "DLAA" : "super resolution",
                      quality, m.change ? m.quality : quality, m.preset, m.preset ? "" : " (NGX's default)",
                      static_cast<unsigned>(r), ok(r) ? "" : " -- REFUSED");
    if (!ok(r) && role == DlssFeatureRole::Focus && !m.dlaa) {
        views_set_focus_render(0);
        simqvfr::logf("acc four views dlss: NGX refused the focus views' feature at %ux%u -> %ux%u: the focus views back to "
                      "their full size (DLAA) for this launch", w, h, ow, oh);
    }
    return r;
}

NVSDK_NGX_Result createHook(ID3D11DeviceContext* c, NVSDK_NGX_Feature feature, Bag* bag, NVSDK_NGX_Handle** out) {
    if (feature == NVSDK_NGX_Feature_SuperSampling && bag && !ownDepth && fourViews.load())
        return create_four_views(c, feature, bag, out);
    if (feature == NVSDK_NGX_Feature_SuperSampling && bag && !ownDepth) {
        const unsigned ow = get_ui(bag, NVSDK_NGX_Parameter_OutWidth), oh = get_ui(bag, NVSDK_NGX_Parameter_OutHeight);
        const int quality = get_i(bag, NVSDK_NGX_Parameter_PerfQualityValue);
        unsigned w = get_ui(bag, NVSDK_NGX_Parameter_Width), h = get_ui(bag, NVSDK_NGX_Parameter_Height);
        // The room: ACC's render size above its output; the feature made at its output (the cut's corner is read)
        if (enabled.load() && roomPercent.load() > 100 && ow && oh && (w > ow || h > oh)) {
            simqvfr::logf("acc periphery dlaa: the room: ACC's feature %ux%u -> %ux%u made at %ux%u -> %ux%u (its eyes "
                          "drawn at their output size in the corner)", w, h, ow, oh, ow, oh, ow, oh);
            bag->Set(NVSDK_NGX_Parameter_Width, ow);
            bag->Set(NVSDK_NGX_Parameter_Height, oh);
            w = ow;
            h = oh;
        }
        featuresMade.fetch_add(1);
        featureOut[0] = ow;
        featureOut[1] = oh;
        const bool dlaa = enabled.load() && w == ow && h == oh && quality != NVSDK_NGX_PerfQuality_Value_DLAA;
        const bool nearly = enabled.load() && w * 100 >= ow * 99 && h * 100 >= oh * 99;  // our near-DLAA answer
        if (dlaa) {
            // Quality mode at render = output is DLAA, and its render range is 50-100% of the output (DLAA's own is
            // 99-100%: NGX refused the live periphery's smaller eyes, 2026-11-24 16:27). DLAA's preset hint kept.
            unsigned preset = 0;
            if (ok(bag->Get(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, &preset)) && preset)
                bag->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, preset);
            bag->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxQuality));
            featuresDlaa.fetch_add(1);
        }
        if (logged.fetch_add(1) < 16)
            simqvfr::logf("acc periphery dlaa: a DLSS feature made %ux%u -> %ux%u, quality %d%s", w, h, ow, oh, quality,
                          dlaa                   ? " (made as DLAA)"
                          : nearly ? " (at the periphery DLAA answer)"
                          : enabled.load() && (w != ow || h != oh) ? " (still upscaling: its render size didn't come "
                                                                     "from the query since it was detoured)"
                                                 : "");
    }
    return createOriginal(c, feature, bag, out);
}

// ACC's evaluations: what it upscales or antialiases, and into which texture (the scene's end for its post chain).
namespace {
// ---- The capture (render thread only: ACC evaluates there) ----
struct CapturedTexture {
    ID3D11Texture2D* staging = nullptr;
    std::string name;
    unsigned width = 0, height = 0, format = 0;
};
struct CapturePoint {
    uint64_t at = 0;  // the evaluation count it copies at (both eyes: this one and the next)
    std::vector<CapturedTexture> textures;
    std::vector<const void*> seen;
    uint64_t copiedAt = 0;  // the last evaluation that copied into it; written 6 evaluations later
    bool written = false;
};
unsigned captureCount = 0;
uint64_t captureStart = 0;
CapturePoint capturePoints[2];

void capture_copy(ID3D11DeviceContext* c, CapturePoint& p, void* res, const char* what, bool right) {
    if (!res)
        return;
    for (const void* s : p.seen)
        if (s == res)
            return;
    p.seen.push_back(res);
    ID3D11Texture2D* t = nullptr;
    if (FAILED(static_cast<ID3D11Resource*>(res)->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))))
        return;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    if (d.SampleDesc.Count == 1 && dev) {
        D3D11_TEXTURE2D_DESC sd = d;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        ID3D11Texture2D* s = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &s))) {
            simqvfr::context_hooks::Bypass bypass;
            simqvfr::copy_region(c, s, 0, 0, 0, 0, t, 0, nullptr, "periphery_dlaa.cpp:317");
            p.textures.push_back({s, std::string(right ? "right-" : "left-") + what, d.Width, d.Height,
                                  static_cast<unsigned>(d.Format)});
        }
    }
    if (dev)
        dev->Release();
    t->Release();
}

void capture_write(ID3D11DeviceContext* c, CapturePoint& p, int point) {
    simqvfr::context_hooks::Bypass bypass;
    for (CapturedTexture& ct : p.textures) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(c->Map(ct.staging, 0, D3D11_MAP_READ, 0, &m))) {
            const std::wstring path = simqvfr::log_directory() + L"\\captures\\accdlss-" + std::to_wstring(captureCount) +
                                      L"-" + std::to_wstring(point) + L"-" + std::wstring(ct.name.begin(), ct.name.end()) +
                                      L".raw";
            FILE* f = nullptr;
            if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
                const uint32_t head[5] = {0x57525651u, ct.width, ct.height, ct.format, m.RowPitch};
                std::fwrite(head, sizeof(head), 1, f);
                std::fwrite(m.pData, m.RowPitch, ct.height, f);
                std::fclose(f);
            }
            c->Unmap(ct.staging, 0);
        }
        ct.staging->Release();
        ct.staging = nullptr;
    }
    simqvfr::logf("acc periphery dlaa: capture %u point %d written: %zu textures", captureCount, point, p.textures.size());
    p.textures.clear();
    p.seen.clear();
    p.written = true;
}

// Before each of ACC's evaluations (render thread).
void capture_step(ID3D11DeviceContext* c, const Bag* bag, uint64_t seq) {
    if (captureArmed.exchange(false)) {
        for (CapturePoint& p : capturePoints)
            for (CapturedTexture& ct : p.textures)
                if (ct.staging)
                    ct.staging->Release();
        ++captureCount;
        captureStart = seq;
        capturePoints[0] = CapturePoint{};
        capturePoints[1] = CapturePoint{};
        capturePoints[0].at = seq + 2;    // the next frame's two evaluations
        capturePoints[1].at = seq + 480;  // about 240 frames on
        simqvfr::logf("acc periphery dlaa: capture %u armed at evaluation %llu", captureCount,
                      static_cast<unsigned long long>(seq));
    }
    if (!captureStart)
        return;
    if (seq - captureStart <= 1500 && (seq - captureStart) % 30 == 0) {
        float pre = 0, scale = 0;
        bag->Get(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, &pre);
        bag->Get(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, &scale);
        simqvfr::logf("acc periphery dlaa: capture %u, evaluation +%llu: pre-exposure %g, exposure scale %g, render %ux%u",
                      captureCount, static_cast<unsigned long long>(seq - captureStart), pre, scale,
                      get_ui(bag, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width),
                      get_ui(bag, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height));
    }
    for (int k = 0; k < 2; ++k) {
        CapturePoint& p = capturePoints[k];
        if (p.written || !p.at)
            continue;
        if (seq == p.at || seq == p.at + 1) {
            const bool right = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X) > 0;
            const auto take = [&](const char* param, const char* name) {
                ID3D11Resource* r = nullptr;
                if (ok(bag->Get(param, &r)))
                    capture_copy(c, p, r, name, right);
            };
            take(NVSDK_NGX_Parameter_Color, "colour");
            take(NVSDK_NGX_Parameter_Depth, "depth");
            take(NVSDK_NGX_Parameter_MotionVectors, "motion");
            take(NVSDK_NGX_Parameter_ExposureTexture, "exposure");
            p.copiedAt = seq;
        } else if (p.copiedAt && seq >= p.copiedAt + 6) {
            capture_write(c, p, k);
        }
    }
}
// After each evaluation: its output at the capture points.
void capture_after(ID3D11DeviceContext* c, const Bag* bag, uint64_t seq) {
    for (CapturePoint& p : capturePoints)
        if (!p.written && p.at && (seq == p.at || seq == p.at + 1)) {
            ID3D11Resource* r = nullptr;
            if (ok(bag->Get(NVSDK_NGX_Parameter_Output, &r)))
                capture_copy(c, p, r, "output", get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X) > 0);
        }
}
}  // namespace

NVSDK_NGX_Result evaluateHook(ID3D11DeviceContext* c, const NVSDK_NGX_Handle* h, const Bag* bag, void* progress) {
    if (!ownDepth && bag) {
        ID3D11Resource* out = nullptr;
        ID3D11Resource* colour = nullptr;
        bag->Get(NVSDK_NGX_Parameter_Output, &out);
        bag->Get(NVSDK_NGX_Parameter_Color, &colour);
        PeripheryDlaaEval e;
        e.sequence = evaluations.fetch_add(1) + 1;
        e.output = out;
        e.colour = colour;
        e.render[0] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width);
        e.render[1] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
        const auto size_of = [](ID3D11Resource* r, unsigned (&wh)[2]) {
            ID3D11Texture2D* t = nullptr;
            if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) {
                D3D11_TEXTURE2D_DESC d{};
                t->GetDesc(&d);
                wh[0] = d.Width;
                wh[1] = d.Height;
                t->Release();
            }
        };
        size_of(out, e.outputSize);
        e.outBase[0] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X);
        e.outBase[1] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y);
        e.colourBase[0] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X);
        e.colourBase[1] = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y);
        e.eyeOutput[0] = featureOut[0].load();
        e.eyeOutput[1] = featureOut[1].load();
        unsigned colourSize[2] = {};
        size_of(colour, colourSize);
        AcquireSRWLockExclusive(&evalLock);
        prevEval = lastEval;
        lastEval = e;
        bool known = false;
        for (const void* r : recentOutputs)
            known = known || r == out;
        if (!known)
            recentOutputs[recentNext++ % 16] = out;
        ReleaseSRWLockExclusive(&evalLock);
        sequenceNow.store(e.sequence, std::memory_order_relaxed);
        eyeSequence[e.colourBase[0] > 0 ? 1 : 0].store(e.sequence, std::memory_order_relaxed);
        if (e.sequence <= 8 || e.sequence % 1800 == 0)
            simqvfr::logf("acc periphery dlaa: ACC's DLSS evaluation %llu: colour %p %ux%u (render region %ux%u at %u,%u) -> "
                          "output %p %ux%u at %u,%u",
                          static_cast<unsigned long long>(e.sequence), colour, colourSize[0], colourSize[1], e.render[0],
                          e.render[1], e.colourBase[0], e.colourBase[1], out, e.outputSize[0], e.outputSize[1], e.outBase[0],
                          e.outBase[1]);
    }
    // R2's cut: the eye is in its targets' corner at the cut size (the right eye's at its own x), NGX told so.
    if (const unsigned w = cutW.load(); w && bag && !ownDepth) {
        Bag* b = const_cast<Bag*>(bag);
        const unsigned cutHeight = cutH.load();
        const bool right = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X) > 0;
        // Motion vectors in the render's pixels (UE's DLSS: its UV velocity times the render size): the cut's render is
        // smaller, so its scale too (2026-11-24 16:38: dark trails over the periphery at 87%). The history is dropped
        // when the cut's size changes (each eye's next evaluation).
        const unsigned fullW = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width);
        const unsigned fullH = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
        float sx = 0, sy = 0;
        bag->Get(NVSDK_NGX_Parameter_MV_Scale_X, &sx);
        bag->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &sy);
        const bool pixelScaled = std::fabs(sx) > 2 && fullW && fullH;
        if (pixelScaled) {
            b->Set(NVSDK_NGX_Parameter_MV_Scale_X, sx * static_cast<float>(w) / static_cast<float>(fullW));
            b->Set(NVSDK_NGX_Parameter_MV_Scale_Y, sy * static_cast<float>(cutHeight) / static_cast<float>(fullH));
        }
        const unsigned key = w * 65536u + cutHeight;
        if (cutResetKey[right ? 1 : 0].exchange(key) != key)
            b->Set(NVSDK_NGX_Parameter_Reset, 1);
        if (cutMvLogged.fetch_add(1) < 4)
            simqvfr::logf("acc periphery dlaa: the cut: ACC's motion-vector scale %.1f %.1f for %ux%u%s", sx, sy, fullW, fullH,
                          pixelScaled ? ", scaled to the cut" : " (not in pixels: kept)");
        b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, w);
        b->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, cutHeight);
        if (right) {  // each input moved only where ACC had it at the right eye's x (its motion vectors: a texture
                      // of the eye's own size at 0,0, 2026-11-24 17:08 census)
            const unsigned x = cutRightX.load();
            const unsigned depthX = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X);
            const unsigned mvX = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X);
            const unsigned colourX = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X);
            b->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, x);
            if (depthX > 0)
                b->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, x);
            if (mvX > 0)
                b->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, x);
            if (cutBasesLogged.fetch_add(1) < 2)
                simqvfr::logf("acc periphery dlaa: the cut: the right eye's inputs at colour %u, depth %u, motion vectors %u "
                              "(ACC's); colour%s%s moved to %u",
                              colourX, depthX, mvX,
                              depthX > 0 ? ", depth" : "", mvX > 0 ? ", motion vectors" : "", x);
        }
        if (cutLogged.fetch_add(1) < 4)
            simqvfr::logf("acc periphery dlaa: the cut: ACC's DLSS for the %s eye reads %ux%u%s", right ? "right" : "left", w,
                          cutHeight, right ? " from its corner" : "");
    }
    const uint64_t capSeq = sequenceNow.load(std::memory_order_relaxed);
    if (!ownDepth && bag)
        capture_step(c, bag, capSeq);
    const PeripheryDlaaWatch watch = !ownDepth && bag ? evalWatch.load() : nullptr;
    void *wc = nullptr, *wd = nullptr, *wm = nullptr, *we = nullptr, *wo = nullptr;
    float pre = 0, scale = 0;
    unsigned reset = 0;
    bool wright = false;
    if (watch) {
        ID3D11Resource* r = nullptr;
        if (ok(bag->Get(NVSDK_NGX_Parameter_Color, &r))) wc = r;
        r = nullptr;
        if (ok(bag->Get(NVSDK_NGX_Parameter_Depth, &r))) wd = r;
        r = nullptr;
        if (ok(bag->Get(NVSDK_NGX_Parameter_MotionVectors, &r))) wm = r;
        r = nullptr;
        if (ok(bag->Get(NVSDK_NGX_Parameter_ExposureTexture, &r))) we = r;
        r = nullptr;
        if (ok(bag->Get(NVSDK_NGX_Parameter_Output, &r))) wo = r;
        bag->Get(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, &pre);
        bag->Get(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, &scale);
        bag->Get(NVSDK_NGX_Parameter_Reset, &reset);
        wright = get_ui(bag, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X) > 0;
        watch(false, wright, wc, wd, wm, we, wo, pre, scale, reset);
    }
    // Four views: ours if remade for a live preset (four_views_handle)
    const NVSDK_NGX_Handle* use = !ownDepth && bag ? four_views_handle(c, h, const_cast<Bag*>(bag)) : h;
    ++evalDepth;  // NGX's own Direct3D calls while it runs (api_focus.cpp leaves them alone)
    const NVSDK_NGX_Result r = evaluateOriginal(c, use, bag, progress);
    --evalDepth;
    if (watch)
        watch(true, wright, wc, wd, wm, we, wo, pre, scale, reset);
    if (!ownDepth && bag)
        capture_after(c, bag, capSeq);
    return r;
}

}  // namespace

namespace {
bool hook_exports(HMODULE ngx, bool atLoad);
}

bool periphery_dlaa_install(bool on) {
    enabled = on;
    if (installed.load())
        return true;
    HMODULE ngx = GetModuleHandleW(L"_nvngx.dll");
    if (!ngx)
        return false;
    return hook_exports(ngx, false);
}

namespace {

// LdrRegisterDllNotification's callback data (winternl.h has no declaration of its own).
struct DllNotification {
    ULONG flags;
    const UNICODE_STRING* fullName;
    const UNICODE_STRING* baseName;
    PVOID base;
    ULONG size;
};
using DllNotify = VOID(CALLBACK*)(ULONG reason, const DllNotification* data, PVOID context);
using RegisterFn = LONG(NTAPI*)(ULONG flags, DllNotify callback, PVOID context, PVOID* cookie);
PVOID watchCookie = nullptr;

VOID CALLBACK on_dll(ULONG reason, const DllNotification* data, PVOID) {
    constexpr ULONG kLoaded = 1;
    if (reason != kLoaded || !data || !data->baseName || !data->baseName->Buffer || installed.load())
        return;
    const std::wstring_view name(data->baseName->Buffer, data->baseName->Length / sizeof(wchar_t));
    if (name.size() != 10 || _wcsnicmp(name.data(), L"_nvngx.dll", 10) != 0)
        return;
    // Mapped, its DllMain not run yet: its exports detoured, nothing of it called (no bag of our own then).
    hook_exports(static_cast<HMODULE>(data->base), true);
}

}  // namespace

bool periphery_dlaa_watch(bool on) {
    enabled = on;
    if (installed.load() || watchCookie)
        return true;
    if (GetModuleHandleW(L"_nvngx.dll"))
        return periphery_dlaa_install(on);
    const auto reg = reinterpret_cast<RegisterFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
    const bool ok = reg && reg(0, &on_dll, nullptr, &watchCookie) == 0;
    simqvfr::log_line(ok ? "acc periphery dlaa: watching for NGX's load (ACC's DLSS asks its render size right after)"
                         : "acc periphery dlaa: can't watch DLL loads; NGX detoured when found later");
    return ok;
}

namespace {

bool hook_exports(HMODULE ngx, bool atLoad) {
    AcquireSRWLockExclusive(&lock);
    if (tried) {
        ReleaseSRWLockExclusive(&lock);
        return installed.load();
    }
    tried = true;
    ReleaseSRWLockExclusive(&lock);
    void* const capability = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D11_GetCapabilityParameters"));
    void* const allocate = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D11_AllocateParameters"));
    void* const create = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D11_CreateFeature"));
    void* const evaluate = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D11_EvaluateFeature"));
    destroyFn = reinterpret_cast<DestroyFn>(GetProcAddress(ngx, "NVSDK_NGX_D3D11_DestroyParameters"));
    if (!capability || !create) {
        simqvfr::log_line("acc periphery dlaa: _nvngx.dll lacks a D3D11 export (capability parameters / create); ACC's "
                          "DLSS keeps its own render size");
        return false;
    }
    using simqvfr::kHookOk;  // the process's one MinHook (engine/code_patch.h)
    void* const getParameters = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D11_GetParameters"));
    void* const release = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D11_ReleaseFeature"));
    // Each detour's status logged by name; those four views' DLSS needs (capability parameters, create, evaluate) refused:
    // four_views_failed (logged and the headset told), never quietly something else
    std::string report;
    std::vector<void*> made;
    const auto detour = [&](void* target, void* hook, void** original, const char* name) {
        if (!target) {
            report += std::string(report.empty() ? "" : ", ") + name + " absent";
            return false;
        }
        int st = simqvfr::hook_create(target, hook, original);
        if (st == kHookOk)
            st = simqvfr::hook_queue_enable(target);
        report += std::string(report.empty() ? "" : ", ") + name + " " + (st == kHookOk ? "ok" : simqvfr::hook_status_name(st));
        if (st == kHookOk)
            made.push_back(target);
        else
            *original = nullptr;
        return st == kHookOk;
    };
    bool good = detour(capability, reinterpret_cast<void*>(&capabilityHook), reinterpret_cast<void**>(&capabilityOriginal),
                       "capability parameters");
    detour(allocate, reinterpret_cast<void*>(&allocateHook), reinterpret_cast<void**>(&allocateOriginal), "allocate parameters");
    detour(getParameters, reinterpret_cast<void*>(&getParametersHook), reinterpret_cast<void**>(&getParametersOriginal),
           "get parameters");
    const bool evaluated = detour(evaluate, reinterpret_cast<void*>(&evaluateHook), reinterpret_cast<void**>(&evaluateOriginal),
                                  "evaluate");
    const bool released = detour(release, reinterpret_cast<void*>(&releaseHook), reinterpret_cast<void**>(&releaseOriginal),
                                 "release");
    good = detour(create, reinterpret_cast<void*>(&createHook), reinterpret_cast<void**>(&createOriginal), "create") && good;
    // ACC's NGX init: its DLSS DLL's path list (periphery_dlaa_dll_folder); only with a folder to put first
    if (!dllFolder.empty()) {
        const bool a = detour(reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D11_Init_Ext")),
                              reinterpret_cast<void*>(&initExtHook), reinterpret_cast<void**>(&initExtOriginal), "init (ext)");
        const bool b = detour(reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D11_Init_ProjectID")),
                              reinterpret_cast<void*>(&initProjectHook), reinterpret_cast<void**>(&initProjectOriginal),
                              "init (project id)");
        simqvfr::logf("acc four views dlss: NGX's D3D11 init exports %s (%d of 2)%s", a || b ? "detoured" : "NOT detoured",
                      (a ? 1 : 0) + (b ? 1 : 0),
                      !atLoad ? ": too late for this launch (ACC's NGX started before the layer saw it): ACC's own DLSS DLL"
                      : !(a || b) ? ": ACC's own DLSS DLL (its presets only if it is 3.1 or newer)" : "");
    }
    if (good && simqvfr::hook_apply_queued() != kHookOk) {
        report += ", applying them FAILED";
        good = false;
    }
    simqvfr::logf("acc periphery dlaa: NGX's D3D11 exports: %s", report.c_str());
    if (!good) {
        for (void* t : made)
            simqvfr::hook_remove(t);
        releaseOriginal = nullptr;
        simqvfr::log_line("acc periphery dlaa: could not detour NGX's D3D11 exports; ACC's DLSS keeps its own render size");
        four_views_failed("NGX's D3D11 exports couldn't be detoured", report.c_str());
        return false;
    }
    if (!evaluated || !released) {
        releaseOriginal = nullptr;  // (no live preset: features keep the preset they were made with)
        simqvfr::log_line("acc four views dlss: NGX's release couldn't be detoured: presets apply at the next ACC start, "
                          "not live");
    }
    installed = true;
    simqvfr::log_line("acc periphery dlaa: NGX's D3D11 parameter and create exports detoured (_nvngx.dll)");
    if (atLoad)
        return true;  // ACC's own first bag brings the query's callback
    // ACC has its bags already (it started NGX before the layer loaded): one of our own, for the callback it carries.
    Bag* bag = nullptr;
    if (ok(capabilityOriginal(&bag)) && bag) {
        hook_callback_inline(bag);
        if (destroyFn)
            destroyFn(bag);
    }
    return true;
}

}  // namespace

PeripheryDlaaTotals periphery_dlaa_totals() {
    PeripheryDlaaTotals t;
    t.installed = installed.load();
    t.callbackHooked = callbackHooked.load();
    t.queries = queries.load();
    t.forced = forced.load();
    t.featuresMade = featuresMade.load();
    t.featuresDlaa = featuresDlaa.load();
    t.evaluations = evaluations.load();
    for (int i = 0; i < 2; ++i) {
        t.lastTarget[i] = lastTarget[i].load();
        t.lastRender[i] = lastRender[i].load();
    }
    return t;
}

#endif

}  // namespace acc
