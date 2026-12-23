// The game FSR watch (game_fsr.h): MinHook detours on AMD's ffx-api loader exports, a DLL load notification for a
// loader loaded after us, and the bounded "game fsr:" lines. Every detour calls AMD's function with the game's
// arguments as given (or a mod editor's copy of its upscale description) and returns its result as given; what the
// watch reads is copied under a fault guard first.
#include "game_fsr.h"
#include "game_fsr_live.h"

#include <windows.h>
#include <d3d12.h>
#include <intrin.h>

#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <string>
#include <utility>

#include "../engine/code_patch.h"
#include "../log.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace simqvfr::game_fsr {

namespace {

using CreateFn = uint32_t (*)(void** context, const Header* desc, const void* memCb);
using DestroyFn = uint32_t (*)(void** context, const void* memCb);
using DispatchFn = uint32_t (*)(void** context, const Header* desc);
using QueryFn = uint32_t (*)(void** context, Header* desc);

// AMD's loader under its current name, and FSR 3.1's single DLL that exported the same entries.
constexpr const wchar_t* kLoaderNames[] = {L"amd_fidelityfx_loader_dx12.dll", L"amd_fidelityfx_dx12.dll"};
constexpr int kMaxModules = 4;  // loaded copies hooked at once (the game's, the core's own, a reload)
constexpr int kMaxOurRanges = 4;
constexpr uint32_t kReturnOk = 0;
constexpr DWORD kVersionSignature = 0xFEEF04BDu;  // VS_FIXEDFILEINFO's dwSignature

struct Slot {
    HMODULE module = nullptr;
    void* targets[3] = {};  // create, destroy, dispatch
    CreateFn create = nullptr;
    DestroyFn destroy = nullptr;
    DispatchFn dispatch = nullptr;
    QueryFn query = nullptr;
    bool live = false;
};
Slot slots[kMaxModules];

SRWLOCK lock = SRWLOCK_INIT;  // everything below
ContextWatch contexts[kMaxContexts];
int contextCount = 0;
Second second;
uint64_t secondStart = 0;
bool oursSaid = false;
Totals sums;

std::atomic<bool> started{false};
std::atomic<bool> verboseOn{true};        // the watch's dispatch and per-second lines (start's `verbose`)
std::atomic<Observer> observer{nullptr};  // set_observer
// set_editor's two entries (each read once a dispatch; set before the game's FSR runs, cleared only at shutdown)
std::atomic<bool (*)(void*, const DispatchSnap&, bool, DispatchDecision&)> editorBefore{nullptr};
std::atomic<bool (*)(void*, bool)> editorScope{nullptr};
thread_local int inDispatch = 0;  // (this thread inside one of the dispatch detours: a nested call passes through)
Range ours[kMaxOurRanges];
std::atomic<int> oursCount{0};

void say(const std::string& line) {
    log_line(line.c_str());
    AcquireSRWLockExclusive(&lock);
    ++sums.lines;
    ReleaseSRWLockExclusive(&lock);
}
bool verbose() {
    return verboseOn.load(std::memory_order_relaxed);
}

// The observer's call (outside the lock, after AMD's function returned).
void observe(const Seen& seen) {
    if (const Observer o = observer.load(std::memory_order_acquire)) o(seen);
}

Range range_of(HMODULE m) {
    if (!m) return {};
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const char*>(m) + dos->e_lfanew);
    const auto base = reinterpret_cast<uintptr_t>(m);
    return {base, base + nt->OptionalHeader.SizeOfImage};
}

// ---- reads of the game's data, each under a fault guard (no C++ objects in these frames) ----

bool guarded_create(const Header* desc, CreateSnap& s) {
    __try {
        snapshot_create(desc, s);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guarded_dispatch(const Header* desc, DispatchSnap& s) {
    __try {
        snapshot_dispatch(desc, s);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The game's upscale description copied (true: it heads the chain and was read whole).
bool guarded_upscale_head(const Header* desc, DispatchUpscale& out) {
    __try {
        if (!desc || desc->type != kTypeDispatchUpscale) return false;
        out = *reinterpret_cast<const DispatchUpscale*>(desc);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* guarded_context(void* const* context) {
    __try {
        return context ? *context : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The resource's own size and DXGI format (ffx's D3D12 backend hands ID3D12Resource pointers).
void guarded_resource(ResourceSnap& r) {
    __try {
        const D3D12_RESOURCE_DESC d = static_cast<ID3D12Resource*>(r.pointer)->GetDesc();
        r.dxgi = static_cast<int>(d.Format);
        r.realWidth = static_cast<uint32_t>(d.Width), r.realHeight = d.Height;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        r.dxgi = -1;
    }
}

// The debug name's UTF-16 copied out (false: none, or a fault).
bool guarded_name(void* resource, wchar_t (&name)[128]) {
    __try {
        UINT size = sizeof(name) - sizeof(wchar_t);
        if (FAILED(static_cast<ID3D12Resource*>(resource)->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name)))
            return false;
        name[(std::min)(static_cast<size_t>(size / sizeof(wchar_t)), std::size(name) - 1)] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int guarded_list_type(void* list) {
    __try {
        return static_cast<int>(static_cast<ID3D12CommandList*>(list)->GetType());
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// AMD's own query of the provider that serves `context`: -1 when it faulted.
int guarded_query(QueryFn query, void* context, QueryProviderVersion& q) {
    __try {
        return static_cast<int>(query(&context, &q.header));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// ---- bookkeeping (under the lock) ----

ContextWatch* find_context(void* c) {
    for (int i = 0; i < contextCount; ++i)
        if (contexts[i].context == c) return &contexts[i];
    return nullptr;
}

ContextWatch* add_context(void* c) {
    if (contextCount == kMaxContexts) return nullptr;
    ContextWatch& w = contexts[contextCount++];
    w = {};
    w.context = c;
    return &w;
}

// The second's line once a second has passed with anything in it (taken out under the lock, logged after).
std::string take_summary() {
    const uint64_t now = GetTickCount64();
    if (!secondStart) secondStart = now;
    if (now - secondStart < kSummaryPeriodMs) return {};
    secondStart = now;
    bool dispatched = false;
    for (int i = 0; i < contextCount; ++i)
        dispatched = dispatched || contexts[i].dispatchesSecond || contexts[i].changesUnlogged;
    std::string line = second.any() || dispatched ? summary_line(second, contexts, contextCount) : std::string();
    next_second(second, contexts, contextCount);
    return line;
}

void after_summary() {
    AcquireSRWLockExclusive(&lock);
    std::string line = take_summary();
    ReleaseSRWLockExclusive(&lock);
    if (!line.empty()) say(line);
}

enum class Call { kCreate, kDispatch, kDestroy };

bool is_ours_call(uintptr_t from) {
    return is_ours(from, ours, oursCount.load(std::memory_order_acquire));
}

// "module.dll+0x1234" for a return address (the mods have no module_offset of the core's).
std::string where(uintptr_t address) {
    HMODULE m = nullptr;
    wchar_t path[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(address), &m))
        GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* name = std::wcsrchr(path, L'\\');
    char b[MAX_PATH + 32];
    std::snprintf(b, sizeof(b), "%ls+0x%llx", name ? name + 1 : path,
                  static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(m)));
    return b;
}

void count_ours(Call call, uintptr_t from) {
    AcquireSRWLockExclusive(&lock);
    ++sums.ours;
    (call == Call::kCreate     ? second.oursCreates
     : call == Call::kDispatch ? second.oursDispatches
                               : second.oursDestroys)++;
    const bool first = !oursSaid;
    oursSaid = true;
    ReleaseSRWLockExclusive(&lock);
    if (first)
        say("game fsr: a call from Sim-QVFR's own FSR (return address " + where(from) +
            ") skipped: not logged as the game's; ours are counted in the per-second line");
    if (verbose()) after_summary();
}

// ---- the detours' work ----

void provider_line(const Slot& s, void* context) {
    if (!s.query) {
        say("game fsr: ctx " + pointer_text(context) + " provider: not asked (the module has no ffxQuery export)");
        return;
    }
    // Safe here: AMD's own query, on the thread that made the context, right after its creation returned.
    QueryProviderVersion q{};
    q.header.type = kTypeQueryProviderVersion;
    const int r = guarded_query(s.query, context, q);
    char b[256];
    if (r == static_cast<int>(kReturnOk) && q.versionName)
        std::snprintf(b, sizeof(b), "game fsr: ctx %p provider: %.120s (id 0x%llx), asked on its creating thread",
                      context, q.versionName, static_cast<unsigned long long>(q.versionId));
    else
        std::snprintf(b, sizeof(b), "game fsr: ctx %p provider: not read (ffxQuery %s %d)", context,
                      r < 0 ? "faulted," : "returned", r);
    say(b);
}

uint32_t on_create(const Slot& s, uintptr_t from, void** context, const Header* desc, const void* memCb) {
    if (is_ours_call(from)) {
        const uint32_t r = s.create(context, desc, memCb);
        count_ours(Call::kCreate, from);
        return r;
    }
    CreateSnap snap;
    const bool read = guarded_create(desc, snap);
    const uint32_t r = s.create(context, desc, memCb);
    void* const made = r == kReturnOk ? guarded_context(context) : nullptr;
    AcquireSRWLockExclusive(&lock);
    ++sums.gameCreates, ++second.creates;
    ContextWatch* w = made ? find_context(made) : nullptr;
    if (made && !w && !(w = add_context(made))) ++second.untracked;
    if (w && read && snap.upscale)
        w->createKnown = true, w->maxRender = snap.maxRender, w->maxUpscale = snap.maxUpscale,
        w->createFlags = snap.flags;
    const int live = contextCount;
    ReleaseSRWLockExclusive(&lock);
    say(read ? create_line(snap, r, made, GetCurrentThreadId(), live)
             : "game fsr: ffxCreateContext by the game: its descs couldn't be read (a fault, caught); returned " +
                   std::to_string(r) + ", context " + pointer_text(made));
    if (made) provider_line(s, made);
    if (made && read && snap.upscale) {
        Seen seen;
        seen.kind = Seen::kCreate;
        seen.context = made;
        seen.createKnown = true;
        seen.maxRender = snap.maxRender, seen.maxUpscale = snap.maxUpscale, seen.createFlags = snap.flags;
        observe(seen);
    }
    if (verbose()) after_summary();
    return r;
}

void fill_logged(DispatchSnap& d) {
    if (d.commandList) d.listType = guarded_list_type(d.commandList);
    for (ResourceSnap& r : d.resources)
        if (r.pointer) guarded_resource(r);
}

uint32_t on_game_dispatch(const Slot& s, uintptr_t from, void** context, const Header* desc) {
    if (is_ours_call(from)) {
        const uint32_t r = s.dispatch(context, desc);
        count_ours(Call::kDispatch, from);
        return r;
    }
    if (inDispatch) return s.dispatch(context, desc);  // (a loader forwarding into another hooked one: once is enough)
    DispatchSnap snap;
    const bool read = guarded_dispatch(desc, snap);
    void* const c = guarded_context(context);
    // A mod's editor (set_editor): decided once, before AMD's call: the scope around it (closed exactly when its open
    // was taken) and AMD handed an edited copy when the upscale description heads the chain.
    const auto before = editorBefore.load(std::memory_order_acquire);
    const auto scope = editorScope.load(std::memory_order_acquire);
    DispatchUpscale mine;
    const Header* use = desc;
    DispatchDecision plan;
    if (read && snap.upscale && before) {
        const bool heads = guarded_upscale_head(desc, mine);
        if (before(c, snap, heads, plan) && plan.edit && heads) {
            mine = live_fsr_copy(mine, plan.values);
            use = &mine.header;
        }
    }
    const bool opened = plan.scope && scope && snap.commandList && scope(snap.commandList, true);
    ++inDispatch;
    const uint32_t r = s.dispatch(context, use);
    --inDispatch;
    if (opened) scope(snap.commandList, false);
    if (!read) return r;
    Decision decision;
    std::string jitter, summary;
    uint64_t number = 0;
    bool fresh = false;
    Seen seen;
    seen.kind = Seen::kDispatch;
    seen.context = c;
    seen.dispatch = &snap;
    AcquireSRWLockExclusive(&lock);
    ++sums.gameDispatches;
    sums.gameUpscales += snap.upscale ? 1 : 0;
    ContextWatch* w = find_context(c);
    if (!w && (w = add_context(c)) != nullptr) fresh = true;  // (made before the watch was on)
    if (w) {
        decision = game_fsr::on_dispatch(*w, snap);
        number = w->dispatches;
        if (decision.jitterLine) jitter = jitter_line(*w);
        seen.createKnown = w->createKnown, seen.maxRender = w->maxRender, seen.maxUpscale = w->maxUpscale;
        seen.createFlags = w->createFlags;
    } else {
        ++second.untracked;
    }
    second.resets += snap.reset ? 1 : 0;
    second.lastPreExposure = snap.preExposure;
    summary = take_summary();
    ReleaseSRWLockExclusive(&lock);
    if (snap.upscale) observe(seen);  // (AMD's function has returned: the game's call is done as it made it)
    if (!verbose()) return r;
    if (fresh) say("game fsr: ctx " + pointer_text(c) + " first seen at a dispatch (made before the watch was on)");
    if (decision.log) {
        fill_logged(snap);
        say(dispatch_line(snap, c, number, decision.why, GetCurrentThreadId()) + "; returned " + std::to_string(r));
    }
    if (!jitter.empty()) say(jitter);
    if (!summary.empty()) say(summary);
    return r;
}

uint32_t on_destroy(const Slot& s, uintptr_t from, void** context, const void* memCb) {
    if (is_ours_call(from)) {
        const uint32_t r = s.destroy(context, memCb);
        count_ours(Call::kDestroy, from);
        return r;
    }
    void* const c = guarded_context(context);
    const uint32_t r = s.destroy(context, memCb);
    uint64_t seen = 0;
    AcquireSRWLockExclusive(&lock);
    ++sums.gameDestroys, ++second.destroys;
    if (ContextWatch* w = find_context(c)) {
        seen = w->dispatches;
        *w = contexts[--contextCount];
    }
    const int live = contextCount;
    ReleaseSRWLockExclusive(&lock);
    char b[200];
    std::snprintf(b, sizeof(b),
                  "game fsr: ffxDestroyContext by the game: ctx %p, returned %u, thread %lu, its dispatches seen %llu, "
                  "game contexts live %d",
                  c, r, GetCurrentThreadId(), static_cast<unsigned long long>(seen), live);
    say(b);
    Seen gone;
    gone.kind = Seen::kDestroy;
    gone.context = c;
    observe(gone);
    if (verbose()) after_summary();
    return r;
}

// One set of detours per slot: each knows which module's originals it calls.
template <int N>
uint32_t create_detour(void** context, const Header* desc, const void* memCb) {
    return on_create(slots[N], reinterpret_cast<uintptr_t>(_ReturnAddress()), context, desc, memCb);
}
template <int N>
uint32_t destroy_detour(void** context, const void* memCb) {
    return on_destroy(slots[N], reinterpret_cast<uintptr_t>(_ReturnAddress()), context, memCb);
}
template <int N>
uint32_t dispatch_detour(void** context, const Header* desc) {
    return on_game_dispatch(slots[N], reinterpret_cast<uintptr_t>(_ReturnAddress()), context, desc);
}
template <int... N>
auto detours(std::integer_sequence<int, N...>) {
    struct Set {
        void* create[sizeof...(N)];
        void* destroy[sizeof...(N)];
        void* dispatch[sizeof...(N)];
    };
    return Set{{reinterpret_cast<void*>(&create_detour<N>)...},
               {reinterpret_cast<void*>(&destroy_detour<N>)...},
               {reinterpret_cast<void*>(&dispatch_detour<N>)...}};
}
const auto kDetours = detours(std::make_integer_sequence<int, kMaxModules>{});

// ---- the module ----

std::string module_facts(HMODULE m) {
    wchar_t path[MAX_PATH] = L"?";
    GetModuleFileNameW(m, path, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA a{};
    const unsigned long long bytes = GetFileAttributesExW(path, GetFileExInfoStandard, &a)
                                         ? (static_cast<unsigned long long>(a.nFileSizeHigh) << 32) | a.nFileSizeLow
                                         : 0;
    // The file version from the mapped image's own resource (no file read, nothing loaded).
    unsigned v[4] = {};
    bool versioned = false;
    if (HRSRC res = FindResourceW(m, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16)))  // RT_VERSION
        if (HGLOBAL g = LoadResource(m, res)) {
            const auto* p = static_cast<const BYTE*>(LockResource(g));
            const DWORD size = SizeofResource(m, res);
            for (DWORD i = 0; p && i + sizeof(VS_FIXEDFILEINFO) <= size; i += 4) {
                const auto* f = reinterpret_cast<const VS_FIXEDFILEINFO*>(p + i);
                if (f->dwSignature != kVersionSignature) continue;
                v[0] = HIWORD(f->dwFileVersionMS), v[1] = LOWORD(f->dwFileVersionMS);
                v[2] = HIWORD(f->dwFileVersionLS), v[3] = LOWORD(f->dwFileVersionLS);
                versioned = true;
                break;
            }
        }
    char b[MAX_PATH * 3 + 128];
    std::snprintf(b, sizeof(b), "%ls (%llu bytes, file version %s, at %p)", path, bytes,
                  versioned ? (std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(v[2]) + "." +
                               std::to_string(v[3]))
                                  .c_str()
                            : "not read",
                  static_cast<void*>(m));
    return b;
}

bool is_loader_name(const wchar_t* name, size_t chars) {
    for (const wchar_t* n : kLoaderNames)
        if (std::wcslen(n) == chars && _wcsnicmp(name, n, chars) == 0) return true;
    return false;
}

// A module being unloaded: its detours removed while its image is still mapped, the slot freed.
void forget_module(HMODULE m) {
    for (Slot& s : slots) {
        if (!s.live || s.module != m) continue;
        for (void* t : s.targets)
            if (t && readable(t, 16)) hook_remove(t);
        s.live = false;
        say("game fsr: " + pointer_text(m) + " (AMD's loader) unloads: its detours removed");
    }
}

// The DLL load notification (ntdll's LdrRegisterDllNotification; its data as ntdll hands it).
struct UnicodeText {
    USHORT bytes, capacity;
    const wchar_t* text;
};
struct DllNotification {
    ULONG flags;
    const UnicodeText* fullName;
    const UnicodeText* baseName;
    void* base;
    ULONG imageSize;
};
constexpr ULONG kDllLoaded = 1, kDllUnloaded = 2;
using RegisterFn = LONG(NTAPI*)(ULONG flags, void* callback, void* context, void** cookie);

void CALLBACK on_dll(ULONG reason, const DllNotification* data, void*) {
    if (!data || !data->baseName || !data->baseName->text ||
        !is_loader_name(data->baseName->text, data->baseName->bytes / sizeof(wchar_t)))
        return;
    // (under the loader lock: MinHook neither loads nor waits on a module, so hooking here is as elsewhere)
    if (reason == kDllLoaded)
        watch_module(data->base, "when it loaded (a DLL load notification)");
    else if (reason == kDllUnloaded)
        forget_module(static_cast<HMODULE>(data->base));
}

bool watch_loads() {
    const auto reg =
        reinterpret_cast<RegisterFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
    void* cookie = nullptr;
    return reg && reg(0, reinterpret_cast<void*>(&on_dll), nullptr, &cookie) >= 0;
}

int watch_loaded() {
    int found = 0;
    HMODULE modules[1024];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return 0;
    const DWORD count = (std::min)(bytes / static_cast<DWORD>(sizeof(HMODULE)), static_cast<DWORD>(std::size(modules)));
    for (DWORD i = 0; i < count; ++i) {
        wchar_t name[MAX_PATH];
        const DWORD n = K32GetModuleBaseNameW(GetCurrentProcess(), modules[i], name, MAX_PATH);
        if (n && is_loader_name(name, n) && watch_module(modules[i], "already loaded at the watch's start")) ++found;
    }
    return found;
}

}  // namespace

void set_editor(const Editor& e) {
    editorBefore.store(e.before, std::memory_order_release);
    editorScope.store(e.scope, std::memory_order_release);
}

void set_observer(Observer o) {
    observer.store(o, std::memory_order_release);
}

std::string name_of(void* resource) {
    wchar_t name[128] = {};
    if (!resource || !guarded_name(resource, name) || !name[0]) return {};
    char out[384];
    const int n = WideCharToMultiByte(CP_UTF8, 0, name, -1, out, sizeof(out), nullptr, nullptr);
    return n > 1 ? std::string(out, static_cast<size_t>(n - 1)) : std::string();
}

void set_our_ranges(const Range* ranges, int count) {
    count = (std::max)(0, (std::min)(count, kMaxOurRanges));
    for (int i = 0; i < count; ++i) ours[i] = ranges[i];
    oursCount.store(count, std::memory_order_release);
}

Totals totals() {
    AcquireSRWLockShared(&lock);
    const Totals t = sums;
    ReleaseSRWLockShared(&lock);
    return t;
}

bool watch_module(void* module, const char* how) {
    const auto m = static_cast<HMODULE>(module);
    int n = -1;
    AcquireSRWLockExclusive(&lock);
    for (int i = 0; i < kMaxModules; ++i) {
        if (slots[i].live && slots[i].module == m) {
            ReleaseSRWLockExclusive(&lock);
            return true;  // (already hooked: a load seen twice)
        }
        if (!slots[i].live && n < 0) n = i;
    }
    if (n >= 0) slots[n] = {}, slots[n].module = m, slots[n].live = true;  // (reserved; cleared again on failure)
    ReleaseSRWLockExclusive(&lock);
    const std::string facts = module_facts(m);
    if (n < 0) {
        say("game fsr: " + facts + " not hooked: " + std::to_string(kMaxModules) +
            " copies of AMD's loader are already");
        return false;
    }
    Slot& s = slots[n];
    s.targets[0] = reinterpret_cast<void*>(GetProcAddress(m, "ffxCreateContext"));
    s.targets[1] = reinterpret_cast<void*>(GetProcAddress(m, "ffxDestroyContext"));
    s.targets[2] = reinterpret_cast<void*>(GetProcAddress(m, "ffxDispatch"));
    s.query = reinterpret_cast<QueryFn>(GetProcAddress(m, "ffxQuery"));
    const auto fail = [&](const std::string& why) {
        s.live = false;
        say("game fsr: " + facts + " found " + how + " but not hooked: " + why + "; the game runs on untouched");
        return false;
    };
    if (!s.targets[0] || !s.targets[1] || !s.targets[2])
        return fail("it lacks ffxCreateContext, ffxDestroyContext or ffxDispatch");
    if (!minhook_ready("game fsr", ": not hooked")) return fail("MinHook isn't ready");
    void* const mine[3] = {kDetours.create[n], kDetours.destroy[n], kDetours.dispatch[n]};
    void** const originals[3] = {reinterpret_cast<void**>(&s.create), reinterpret_cast<void**>(&s.destroy),
                                 reinterpret_cast<void**>(&s.dispatch)};
    int made = 0, status = kHookOk;
    for (; made < 3 && (status = hook_create(s.targets[made], mine[made], originals[made])) == kHookOk; ++made) {
    }
    for (int i = 0; status == kHookOk && i < 3; ++i) status = hook_enable(s.targets[i]);
    if (status != kHookOk) {
        for (int i = 0; i < made; ++i) hook_remove(s.targets[i]);
        return fail(std::string("MinHook said ") + hook_status_name(status));
    }
    say("game fsr: hooked " + facts + ", found " + how +
        ": ffxCreateContext, ffxDestroyContext, ffxDispatch detoured (watch only: arguments and results passed "
        "through untouched); ffxQuery " +
        (s.query ? "found (each game context's provider asked once)" : "missing (no provider lines)"));
    return true;
}

void start(const char* game, const char* refusal, bool verbose) {
    if (started.exchange(true)) return;
    verboseOn.store(verbose, std::memory_order_relaxed);
    if (refusal) {
        logf("game fsr: watch asked for by %s but not installed: %s", game, refusal);
        return;
    }
    const HMODULE self = reinterpret_cast<HMODULE>(&__ImageBase), core = GetModuleHandleW(L"sim-qvfr.dll");
    Range mine[2] = {range_of(self)};
    int count = 1;
    if (core && core != self) mine[count++] = range_of(core);
    set_our_ranges(mine, count);
    // The notification first, so a loader loaded meanwhile is seen by one of the two (a second sight is a no-op).
    const bool notified = watch_loads();
    logf(
        "game fsr: watch on (%s): AMD's ffx-api loader calls of the game %s, never changed; ours told by their "
        "return address (in this module%s); loads after now %s",
        game, verbose ? "logged" : "seen (its dispatch and per-second lines off: not the watch's diagnostic)",
        count > 1 ? " or sim-qvfr.dll" : "",
        notified ? "seen through a DLL load notification" : "NOT seen (LdrRegisterDllNotification failed)");
    if (watch_loaded() == 0)
        say(notified ? "game fsr: no ffx-api loader (amd_fidelityfx_loader_dx12.dll or amd_fidelityfx_dx12.dll) loaded "
                       "yet: hooked when one loads; no further line if none ever does"
                     : "game fsr: no ffx-api loader loaded and later loads aren't seen: nothing watched");
}

}  // namespace simqvfr::game_fsr
