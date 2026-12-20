// Texture widening (texture_widen.h).
#include "texture_widen.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "code_patch.h"
#include "multi_view_shaders.h"
#include "object_vtable.h"
#include "../log.h"
#include "MinHook.h"

namespace simqvfr::widen {
namespace {

using Record = WidenedRecord;

std::mutex ruleMutex;
Rule rule;  // under ruleMutex
std::atomic<bool> ruleActive{false};
std::atomic<uint32_t> offeredW{0}, offeredH{0};
std::atomic<uint64_t> widenedCount{0}, extraByteCount{0};
std::atomic<int> refusedLogged{0}, widenedLogged{0};
std::atomic<int64_t> firstMatchQpc{0};  // first_match_qpc

std::mutex ownMutex;
std::vector<HMODULE> ownModules;  // the mods' DLLs (own_module)

HMODULE module_at(const void* address) {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(address), &m);
    return m;
}

thread_local int ownDepth = 0;  // OwnScope

// The core's own code (this module, when it is a DLL of its own) or a mod's made the call, or an OwnScope is held.
bool own_caller(const void* caller) {
    if (ownDepth > 0)
        return true;
    if (!caller)
        return false;
    const HMODULE m = module_at(caller);
    if (!m)
        return false;
    static const HMODULE self = module_at(reinterpret_cast<const void*>(&own_caller));
    if (m == self && self != GetModuleHandleW(nullptr))
        return true;
    std::lock_guard guard(ownMutex);
    return std::find(ownModules.begin(), ownModules.end(), m) != ownModules.end();
}

// ---- GetDesc answering the asked size (reportAskedDesc) ----

using GetDescFn = void(STDMETHODCALLTYPE*)(ID3D11Texture2D*, D3D11_TEXTURE2D_DESC*);
using GetDesc1Fn = void(STDMETHODCALLTYPE*)(ID3D11Texture2D1*, D3D11_TEXTURE2D_DESC1*);
constexpr std::size_t kGetDescSlot = 10, kGetDesc1Slot = 11;
constexpr int kMaxClasses = 4;  // distinct texture vtables (d3d11's one class in practice)

struct ClassCopy {
    simqvfr::ObjectVtable vtable;  // installed on the first texture of the class; the others adopt it
    GetDescFn getDesc = nullptr;
    GetDesc1Fn getDesc1 = nullptr;
};
ClassCopy classes[kMaxClasses];
int classCount = 0;  // under classMutex
std::mutex classMutex;
// Each class copy's vtable as a widened texture points at it (published once its entries are all in): a texture whose
// vtable pointer is one of these is a widened one answering the asked size (the function hooks' test, lock-free).
std::atomic<void*> copyVtables[kMaxClasses] = {};

bool record_of(ID3D11DeviceChild* object, Record& r) { return widened_record(object, r); }

// A call through a class copy's GetDesc / GetDesc1 entry is on its way on this thread (the function hooks below count
// it as one through the texture's own vtable entry and leave the answer to the copy: one call, one handler).
thread_local int viaCopy = 0;
struct ViaCopy {
    ViaCopy() { ++viaCopy; }
    ~ViaCopy() { --viaCopy; }
};

template <int I> void STDMETHODCALLTYPE get_desc(ID3D11Texture2D* self, D3D11_TEXTURE2D_DESC* desc) {
    {
        const ViaCopy via;
        classes[I].getDesc(self, desc);
    }
    Record r;
    if (desc && record_of(self, r) && r.reportAsked) {
        desc->Width = r.askedWidth;
        desc->Height = r.askedHeight;
    }
}
template <int I> void STDMETHODCALLTYPE get_desc1(ID3D11Texture2D1* self, D3D11_TEXTURE2D_DESC1* desc) {
    {
        const ViaCopy via;
        classes[I].getDesc1(self, desc);
    }
    Record r;
    if (desc && record_of(self, r) && r.reportAsked) {
        desc->Width = r.askedWidth;
        desc->Height = r.askedHeight;
    }
}

// ---- GetDesc answering the asked size at the FUNCTION level too (reportAskedDesc) ----
// The class copies answer a call made through the texture's own vtable. A caller that reaches d3d11's GetDesc another
// way (a pointer to the function cached from a vtable, another hooker's thunk in d3d11's class vtable that calls d3d11's
// function as it saved it) would read the real size of a widened texture. So at the rule's first widened creation (the
// rule set with reportAskedDesc), before that texture is handed back, d3d11's own GetDesc and GetDesc1 are hooked with
// the process's MinHook, for the process's life: their addresses from three throwaway textures (8x8, made on the game's
// device through the creation entry the widened one is about to use, as asked: a multisampled render target, a
// single-sampled one, a multisampled depth; each distinct function hooked), each checked against the entry d3d11.dll's
// file holds (an entry another hooker overwrote in place leads to its code: d3d11's own function hooked instead), the
// outcome logged ("texture widen: GetDesc function hook ..."). The hook calls d3d11's function, then, for a texture on a
// class copy (a widened one whose GetDesc answers the asked size: its vtable pointer, one compare per class), writes the
// asked size, unless the call came through the copy's own entry (the copy writes it: one handler a call). Every other
// texture's call is d3d11's alone. D3D11's own validation (views, clears, copies, resolves) doesn't go through GetDesc
// (texture_widen_getdesc_test counts the calls); real_texture_desc puts the record's real size over whatever GetDesc
// answered. Never hooked for a rule without reportAskedDesc, or with none.
constexpr int kMaxFunctions = 3;  // distinct GetDesc (and GetDesc1) functions among the three throwaways' classes
std::atomic<int> fnState{0};      // 0 not asked, 1 hooked, 2 refused
std::atomic<bool> fnAllowed{true};
bool refusedBySwitch = false;  // the refusal was allow_function_hook(false)'s (under fnMutex)
std::mutex fnMutex;
GetDescFn realGetDesc[kMaxFunctions] = {};
GetDesc1Fn realGetDesc1[kMaxFunctions] = {};
void* fnTargets[2 * kMaxFunctions] = {};  // GetDesc's, then GetDesc1's (null: none)
std::atomic<uint64_t> callsThroughVtable{0}, callsPastVtable{0}, callsFromRuntime{0};
HMODULE d3d11Module = nullptr, dxgiModule = nullptr;

bool on_class_copy(const void* self) {
    void* const vt = *static_cast<void* const*>(self);
    for (const auto& c : copyVtables) {
        void* const v = c.load(std::memory_order_acquire);
        if (!v)
            return false;
        if (v == vt)
            return true;
    }
    return false;
}

std::mutex callerMutex;
std::vector<HMODULE> callersSaid;  // the caller modules a call past the vtable entry was said for (under callerMutex)

// A call on a widened texture that reached d3d11's function past the texture's own vtable entry: counted, and said once
// per calling module (the immediate caller's; a call from d3d11.dll or dxgi.dll is judged by the first module outside
// them on the stack, the stack's first frames there named).
__declspec(noinline) void past_vtable(void* caller) {
    callsPastVtable.fetch_add(1, std::memory_order_relaxed);
    const HMODULE m = module_at(caller);
    const bool runtime = m && (m == d3d11Module || m == dxgiModule);
    if (runtime)
        callsFromRuntime.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard guard(callerMutex);
        if (std::find(callersSaid.begin(), callersSaid.end(), m) != callersSaid.end() || callersSaid.size() >= 16)
            return;
        callersSaid.push_back(m);
    }
    void* frames[32] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 32, frames, nullptr);
    static const HMODULE self = module_at(reinterpret_cast<const void*>(&past_vtable));
    std::string stack;
    int named = 0;
    for (USHORT i = 0; i < n && named < 3; ++i) {
        const HMODULE f = module_at(frames[i]);
        if (f == d3d11Module || f == dxgiModule || f == self)
            continue;
        stack += (stack.empty() ? "" : ", ") + simqvfr::mvs::mvr_probe_where(frames[i]);
        ++named;
    }
    logf("texture widen: GetDesc on a widened texture reached d3d11's function past the texture's own vtable entry, "
         "called by %s%s (stack: %s): answered the asked size",
         simqvfr::mvs::mvr_probe_where(caller).c_str(), runtime ? " (D3D11's own code)" : "",
         stack.empty() ? "no frame outside d3d11/dxgi" : ("first frames outside d3d11/dxgi " + stack).c_str());
}

template <int K> void STDMETHODCALLTYPE fn_get_desc(ID3D11Texture2D* self, D3D11_TEXTURE2D_DESC* desc) {
    realGetDesc[K](self, desc);
    if (!desc || !self || !on_class_copy(self))
        return;
    if (viaCopy > 0) {
        callsThroughVtable.fetch_add(1, std::memory_order_relaxed);
        return;  // the copy's entry answers
    }
    Record r;
    if (!record_of(self, r) || !r.reportAsked)
        return;
    past_vtable(_ReturnAddress());
    desc->Width = r.askedWidth;
    desc->Height = r.askedHeight;
}
template <int K> void STDMETHODCALLTYPE fn_get_desc1(ID3D11Texture2D1* self, D3D11_TEXTURE2D_DESC1* desc) {
    realGetDesc1[K](self, desc);
    if (!desc || !self || !on_class_copy(self))
        return;
    if (viaCopy > 0) {
        callsThroughVtable.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Record r;
    if (!record_of(self, r) || !r.reportAsked)
        return;
    past_vtable(_ReturnAddress());
    desc->Width = r.askedWidth;
    desc->Height = r.askedHeight;
}
void* const kFnGetDesc[kMaxFunctions] = {reinterpret_cast<void*>(&fn_get_desc<0>),
                                         reinterpret_cast<void*>(&fn_get_desc<1>),
                                         reinterpret_cast<void*>(&fn_get_desc<2>)};
void* const kFnGetDesc1[kMaxFunctions] = {reinterpret_cast<void*>(&fn_get_desc1<0>),
                                          reinterpret_cast<void*>(&fn_get_desc1<1>),
                                          reinterpret_cast<void*>(&fn_get_desc1<2>)};

// The texture creation the throwaways are made through: the widened creation's own entry (one of the two kinds).
struct Maker {
    ID3D11Device* device = nullptr;
    Create2DFn create = nullptr;
    ID3D11Device3* device3 = nullptr;
    Create2D1Fn create1 = nullptr;
    HRESULT make(UINT samples, DXGI_FORMAT format, UINT bind, ID3D11Texture2D** out) const {
        *out = nullptr;
        if (create) {
            const D3D11_TEXTURE2D_DESC d = {8, 8, 1, 1, format, {samples, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
            return create(device, &d, nullptr, out);
        }
        const D3D11_TEXTURE2D_DESC1 d = {8,      8,       1, 1, format, {samples, 0}, D3D11_USAGE_DEFAULT,
                                         bind,   0,       0, D3D11_TEXTURE_LAYOUT_UNDEFINED};
        ID3D11Texture2D1* t1 = nullptr;
        const HRESULT hr = create1(device3, &d, nullptr, &t1);
        *out = t1;  // (ID3D11Texture2D1 is an ID3D11Texture2D)
        return hr;
    }
};

// The function hooks' install (fnMutex held; fnState 0): false with the refusal logged.
bool hook_functions(const Maker& maker, uint32_t samples) {
    const auto refuse = [](const std::string& why) {
        logf("texture widen: GetDesc function hook refused (%s): a widened texture's GetDesc answers the asked size "
             "through its own vtable entry only",
             why.c_str());
        return false;
    };
    refusedBySwitch = !fnAllowed.load(std::memory_order_acquire);
    if (refusedBySwitch)
        return refuse("turned off by the tests (allow_function_hook)");
    wchar_t system[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(system, MAX_PATH);
    HMODULE d3d11 = n && n < MAX_PATH - 12 ? GetModuleHandleW((std::wstring(system) + L"\\d3d11.dll").c_str()) : nullptr;
    if (!d3d11)
        d3d11 = GetModuleHandleW(L"d3d11.dll");
    if (!d3d11)
        return refuse("d3d11.dll isn't loaded");
    d3d11Module = d3d11;
    dxgiModule = GetModuleHandleW(L"dxgi.dll");
    struct Kind {
        const char* what;
        UINT samples;
        DXGI_FORMAT format;
        UINT bind;
    };
    const UINT ms = std::max(2u, samples);
    const Kind kinds[3] = {
        {"a multisampled render target", ms, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE},
        {"a single-sampled render target", 1, DXGI_FORMAT_R8G8B8A8_UNORM,
         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE},
        {"a multisampled depth", ms, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE}};
    void* getDesc[kMaxFunctions] = {}, *getDesc1[kMaxFunctions] = {};
    int nDesc = 0, nDesc1 = 0;
    std::string line = "texture widen: GetDesc function hook diagnostics:";
    for (const Kind& k : kinds) {
        ID3D11Texture2D* t = nullptr;
        HRESULT hr;
        {
            const OwnScope own;
            hr = maker.make(k.samples, k.format, k.bind, &t);
        }
        if (FAILED(hr) || !t) {
            if (t)
                t->Release();
            line += std::string(" ") + k.what + ": couldn't be made;";
            continue;
        }
        void* const* vt = *reinterpret_cast<void* const* const*>(t);
        ID3D11Texture2D1* t1 = nullptr;
        const bool has1 = SUCCEEDED(t->QueryInterface(__uuidof(ID3D11Texture2D1), reinterpret_cast<void**>(&t1))) && t1 &&
                          static_cast<void*>(t1) == static_cast<void*>(t) &&
                          *reinterpret_cast<void* const* const*>(t1) == vt;
        if (t1)
            t1->Release();
        t->Release();
        if (module_at(vt) != d3d11)
            return refuse(std::string(k.what) + "'s vtable lies in " + simqvfr::mvs::mvr_probe_where(vt) +
                          ", not in d3d11.dll: d3d11's own GetDesc can't be read from it");
        line += std::string(" ") + k.what + ": vtable " + simqvfr::mvs::mvr_probe_where(vt);
        for (int which = 0; which < (has1 ? 2 : 1); ++which) {
            void* const entry = vt[which ? kGetDesc1Slot : kGetDescSlot];
            std::string why;
            void* const file = simqvfr::mvs::mvr_probe_file_entry(d3d11, vt + (which ? kGetDesc1Slot : kGetDescSlot), why);
            void* fn = nullptr;
            const char* name = which ? "GetDesc1" : "GetDesc";
            if (file) {
                fn = file;
                line += std::string(", ") + name + " " + simqvfr::mvs::mvr_probe_where(entry) +
                        (entry == file ? " (the file's entry)"
                                       : " (overwritten in place: the file's entry " + simqvfr::mvs::mvr_probe_where(file) +
                                             " hooked)");
            } else if (module_at(entry) == d3d11) {
                fn = entry;
                line += std::string(", ") + name + " " + simqvfr::mvs::mvr_probe_where(entry) + " (the file's entry not read: " +
                        why + ")";
            } else {
                return refuse(std::string(k.what) + "'s " + name + " entry leads to " +
                              simqvfr::mvs::mvr_probe_where(entry) + ", outside d3d11.dll, and d3d11's own couldn't be "
                              "read from its file: " + why);
            }
            void** list = which ? getDesc1 : getDesc;
            int& count = which ? nDesc1 : nDesc;
            if (std::find(list, list + count, fn) == list + count) {
                if (count >= kMaxFunctions)
                    return refuse(std::string("more than 3 distinct ") + name + " functions");
                list[count++] = fn;
            }
        }
        line += ";";
    }
    if (!nDesc)
        return refuse("no throwaway texture could be made on the game's device");
    for (int i = 0; i < nDesc; ++i)
        for (int j = 0; j < nDesc1; ++j)
            if (getDesc[i] == getDesc1[j])
                return refuse("GetDesc and GetDesc1 are one function, " + simqvfr::mvs::mvr_probe_where(getDesc[i]));
    line += nDesc == 1 ? " one GetDesc for the three" : " DIFFERENT GetDesc functions for the classes: each hooked";
    log_line(line.c_str());
    if (!simqvfr::minhook_ready("texture widen"))
        return refuse("MinHook couldn't be initialised");
    std::vector<void*> made;
    const auto undo = [&] {
        for (void* f : made)
            MH_RemoveHook(f);
    };
    for (int which = 0; which < 2; ++which) {
        void** list = which ? getDesc1 : getDesc;
        const int count = which ? nDesc1 : nDesc;
        for (int i = 0; i < count; ++i) {
            void** original = which ? reinterpret_cast<void**>(&realGetDesc1[i]) : reinterpret_cast<void**>(&realGetDesc[i]);
            const MH_STATUS s = MH_CreateHook(list[i], which ? kFnGetDesc1[i] : kFnGetDesc[i], original);
            if (s != MH_OK) {
                undo();
                return refuse(std::string(which ? "GetDesc1" : "GetDesc") + " at " +
                              simqvfr::mvs::mvr_probe_where(list[i]) + " couldn't be hooked: " +
                              (s == MH_ERROR_ALREADY_CREATED ? "another hook of ours is on it" : MH_StatusToString(s)));
            }
            made.push_back(list[i]);
        }
    }
    for (void* f : made)
        MH_QueueEnableHook(f);
    if (MH_ApplyQueued() != MH_OK) {
        undo();
        return refuse("the hooks couldn't be turned on");
    }
    for (int i = 0; i < nDesc; ++i)
        fnTargets[i] = getDesc[i];
    for (int i = 0; i < nDesc1; ++i)
        fnTargets[kMaxFunctions + i] = getDesc1[i];
    std::string where;
    for (int i = 0; i < nDesc; ++i)
        where += (where.empty() ? "" : ", ") + simqvfr::mvs::mvr_probe_where(getDesc[i]);
    std::string where1;
    for (int i = 0; i < nDesc1; ++i)
        where1 += (where1.empty() ? "" : ", ") + simqvfr::mvs::mvr_probe_where(getDesc1[i]);
    logf("texture widen: d3d11's own ID3D11Texture2D::GetDesc (%s)%s%s%s hooked for the process's life: a widened "
         "texture answers the asked size however its GetDesc is reached (through its own vtable entry, a cached pointer "
         "to the function, another hooker's thunk)",
         where.c_str(), nDesc1 ? " and ID3D11Texture2D1::GetDesc1 (" : "", where1.c_str(), nDesc1 ? ")" : "");
    return true;
}

// Before a widened texture is handed back (rule with reportAskedDesc): the function hooks in, once.
void function_hooks(const Maker& maker, uint32_t samples) {
    if (fnState.load(std::memory_order_acquire) != 0)
        return;
    std::lock_guard guard(fnMutex);
    if (fnState.load(std::memory_order_acquire) != 0)
        return;
    fnState.store(hook_functions(maker, samples) ? 1 : 2, std::memory_order_release);
}
void* const kGetDesc[kMaxClasses] = {reinterpret_cast<void*>(&get_desc<0>), reinterpret_cast<void*>(&get_desc<1>),
                                     reinterpret_cast<void*>(&get_desc<2>), reinterpret_cast<void*>(&get_desc<3>)};
void* const kGetDesc1[kMaxClasses] = {reinterpret_cast<void*>(&get_desc1<0>), reinterpret_cast<void*>(&get_desc1<1>),
                                      reinterpret_cast<void*>(&get_desc1<2>), reinterpret_cast<void*>(&get_desc1<3>)};

// The texture pointed at its class's copy (made with its first texture). False: it couldn't be.
bool report_asked(ID3D11Texture2D* texture) {
    void* const* own = *reinterpret_cast<void* const* const*>(texture);
    std::lock_guard guard(classMutex);
    for (int i = 0; i < classCount; ++i)
        if (classes[i].vtable.own() == own)
            return classes[i].vtable.adopt(texture);
    if (classCount >= kMaxClasses)
        return false;
    ClassCopy& c = classes[classCount];
    if (!c.vtable.install(texture, kGetDescSlot + 1,
                          {{kGetDescSlot, kGetDesc[classCount], reinterpret_cast<void**>(&c.getDesc)}}))
        return false;
    // GetDesc1 where the class has it (ID3D11Texture2D1: every D3D11.3 runtime).
    if (c.vtable.slots() > kGetDesc1Slot)
        c.vtable.add({{kGetDesc1Slot, kGetDesc1[classCount], reinterpret_cast<void**>(&c.getDesc1)}});
    // The copy as the texture points at it now (the last add's): every texture adopted later points at the same.
    copyVtables[classCount].store(*reinterpret_cast<void* const*>(texture), std::memory_order_release);
    ++classCount;
    return true;
}

uint64_t extra_of(const Record& r) {
    const uint64_t bits = format_bits(r.format);
    const uint64_t texels = static_cast<uint64_t>(r.width) * r.height - static_cast<uint64_t>(r.askedWidth) * r.askedHeight;
    return texels * bits / 8 * std::max(1u, r.samples);
}

const char* bind_text(uint32_t bind) {
    return (bind & D3D11_BIND_DEPTH_STENCIL)      ? "depth"
           : (bind & D3D11_BIND_RENDER_TARGET)    ? "render target"
           : bind == D3D11_BIND_SHADER_RESOURCE ? "shader-read-only texture"
                                                  : "other";
}

// After a widened creation: the record, the counts, the GetDesc copy.
void widened_made(ID3D11Texture2D* texture, uint32_t askedW, uint32_t askedH, uint32_t w, uint32_t h, uint32_t format,
                  uint32_t samples, uint32_t bind, uint32_t usage, bool reportAsked) {
    Record r = {askedW, askedH, w, h, format, samples, reportAsked ? 1 : 0};
    texture->SetPrivateData(kWidenedGuid, sizeof(r), &r);
    bool reported = false;
    if (reportAsked && !(reported = report_asked(texture))) {
        r.reportAsked = 0;  // GetDesc answers the real size: say so in its record
        texture->SetPrivateData(kWidenedGuid, sizeof(r), &r);
    }
    widenedCount.fetch_add(1, std::memory_order_relaxed);
    const uint64_t extra = extra_of(r);
    extraByteCount.fetch_add(extra, std::memory_order_relaxed);
    if (widenedLogged.fetch_add(1, std::memory_order_relaxed) < 24)
        logf("texture widen: a %s (bind 0x%x, usage %u), format %u x%u, asked %ux%u, made %ux%u (+%.1f MB)%s",
             bind_text(bind), bind, usage, format, samples,
             askedW, askedH, w, h, extra / (1024.0 * 1024.0),
             !reportAsked ? "; GetDesc answers the real size"
             : reported   ? "; GetDesc answers the asked size"
                          : "; GetDesc answers the real size (its vtable couldn't be copied)");
}

bool rule_for(const Desc& d, uint32_t& w, uint32_t& h, bool& reportAsked) {
    Rule r;
    {
        std::lock_guard guard(ruleMutex);
        r = rule;
    }
    if (!matches(r, d, offeredW.load(std::memory_order_relaxed), offeredH.load(std::memory_order_relaxed)))
        return false;
    if (firstMatchQpc.load(std::memory_order_relaxed) == 0) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        int64_t none = 0;
        firstMatchQpc.compare_exchange_strong(none, now.QuadPart, std::memory_order_relaxed);
    }
    Desc sized = d;
    if (!widened_size(r, sized, w, h)) {
        if (refusedLogged.fetch_add(1, std::memory_order_relaxed) < 4)
            logf("texture widen: a %ux%u texture matched, but %u x %u more is past D3D11's %u: made as asked", d.width,
                 d.height, r.extraWidth, r.extraHeight, D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION);
        return false;
    }
    reportAsked = r.reportAskedDesc;
    return true;
}

}  // namespace

bool matches(const Rule& r, const Desc& d, uint32_t offeredWidth, uint32_t offeredHeight) {
    const uint32_t w = r.width || r.height ? r.width : offeredWidth;
    const uint32_t h = r.width || r.height ? r.height : offeredHeight;
    return w && h && (r.extraWidth || r.extraHeight) && d.samples >= std::max(1u, r.minSamples) && d.width == w &&
           d.height == h && d.arraySize == 1 && d.mipLevels == 1 && (d.bind & r.bindAny) != 0;
}

bool widened_size(const Rule& r, const Desc& d, uint32_t& width, uint32_t& height) {
    const uint64_t w = static_cast<uint64_t>(d.width) + r.extraWidth, h = static_cast<uint64_t>(d.height) + r.extraHeight;
    if (!d.width || !d.height || w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return false;
    width = static_cast<uint32_t>(w);
    height = static_cast<uint32_t>(h);
    return true;
}

bool set_rule(const Rule* r, std::string* why) {
    const auto refuse = [&](const char* reason) {
        if (why)
            *why = reason;
        logf("texture widen: refused (%s); textures are made as asked", reason);
        return false;
    };
    if (!r) {
        const bool was = ruleActive.exchange(false, std::memory_order_acq_rel);
        if (was)
            log_line("texture widen: the rule cleared: textures made from now on as asked");
        return true;
    }
    if (!mvs::mvr_probe_installed())
        return refuse("the multi-view shader service isn't installed: no device's texture creation is seen");
    if (!mvs::mvr_probe_keeps_device_hooks())
        return refuse("SQVFR_MVS_KEEP_DEVICE_HOOKS is off: the device the game makes after its first session wouldn't "
                      "be seen");
    if ((!r->extraWidth && !r->extraHeight) || !r->bindAny)
        return refuse("a rule that widens nothing (no extra size, or no bind flags)");
    if ((r->width == 0) != (r->height == 0))
        return refuse("a size with one side 0");
    {
        std::lock_guard guard(ruleMutex);
        rule = *r;
    }
    const int devices = mvs::mvr_probe_texture_entries();
    ruleActive.store(true, std::memory_order_release);
    const uint32_t w = r->width ? r->width : offeredW.load(), h = r->width ? r->height : offeredH.load();
    logf("texture widen: textures of %ux%u%s with %u+ samples bound as %s widened by %u x %u%s; texture creation hooked "
         "on %d device%s",
         w, h, r->width ? "" : " (the size offered)", std::max(1u, r->minSamples),
         [&] {
             static thread_local char bound[16];
             if (r->bindAny == 0xFFFFFFFFu)
                 return "anything";
             std::snprintf(bound, sizeof(bound), "0x%x", r->bindAny);
             return static_cast<const char*>(bound);
         }(),
         r->extraWidth,
         r->extraHeight, r->reportAskedDesc ? ", GetDesc answering the asked size" : "", devices,
         devices == 1 ? "" : "s");
    return true;
}

bool active() { return ruleActive.load(std::memory_order_acquire); }

OwnScope::OwnScope() { ++ownDepth; }
OwnScope::~OwnScope() { --ownDepth; }

void offered(uint32_t& width, uint32_t& height) {
    width = offeredW.load(std::memory_order_relaxed);
    height = offeredH.load(std::memory_order_relaxed);
}

void note_offered(uint32_t width, uint32_t height) {
    offeredW.store(width, std::memory_order_relaxed);
    offeredH.store(height, std::memory_order_relaxed);
}

void own_module(void* module) {
    if (!module)
        return;
    std::lock_guard guard(ownMutex);
    if (std::find(ownModules.begin(), ownModules.end(), static_cast<HMODULE>(module)) == ownModules.end())
        ownModules.push_back(static_cast<HMODULE>(module));
}

HRESULT create_2d(ID3D11Device* device, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init,
                  ID3D11Texture2D** out, Create2DFn original, const void* caller) {
    if (!active() || !desc || !out || init || own_caller(caller))
        return original(device, desc, init, out);
    const Desc d = {desc->Width, desc->Height, desc->MipLevels, desc->ArraySize, desc->SampleDesc.Count, desc->BindFlags};
    uint32_t w = 0, h = 0;
    bool reportAsked = false;
    if (!rule_for(d, w, h, reportAsked))
        return original(device, desc, init, out);
    if (reportAsked)
        function_hooks(Maker{device, original, nullptr, nullptr}, desc->SampleDesc.Count);
    D3D11_TEXTURE2D_DESC wide = *desc;
    wide.Width = w;
    wide.Height = h;
    const HRESULT hr = original(device, &wide, init, out);
    if (FAILED(hr) || !*out) {
        if (refusedLogged.fetch_add(1, std::memory_order_relaxed) < 4)
            logf("texture widen: D3D11 refused a %ux%u texture (0x%08lx): made as asked (%ux%u)", w, h,
                 static_cast<unsigned long>(hr), desc->Width, desc->Height);
        return original(device, desc, init, out);
    }
    widened_made(*out, desc->Width, desc->Height, w, h, desc->Format, desc->SampleDesc.Count, desc->BindFlags,
                 static_cast<uint32_t>(desc->Usage), reportAsked);
    return hr;
}

HRESULT create_2d1(ID3D11Device3* device, const D3D11_TEXTURE2D_DESC1* desc, const D3D11_SUBRESOURCE_DATA* init,
                   ID3D11Texture2D1** out, Create2D1Fn original, const void* caller) {
    if (!active() || !desc || !out || init || own_caller(caller))
        return original(device, desc, init, out);
    const Desc d = {desc->Width, desc->Height, desc->MipLevels, desc->ArraySize, desc->SampleDesc.Count, desc->BindFlags};
    uint32_t w = 0, h = 0;
    bool reportAsked = false;
    if (!rule_for(d, w, h, reportAsked))
        return original(device, desc, init, out);
    if (reportAsked)
        function_hooks(Maker{nullptr, nullptr, device, original}, desc->SampleDesc.Count);
    D3D11_TEXTURE2D_DESC1 wide = *desc;
    wide.Width = w;
    wide.Height = h;
    const HRESULT hr = original(device, &wide, init, out);
    if (FAILED(hr) || !*out) {
        if (refusedLogged.fetch_add(1, std::memory_order_relaxed) < 4)
            logf("texture widen: D3D11 refused a %ux%u texture (0x%08lx): made as asked (%ux%u)", w, h,
                 static_cast<unsigned long>(hr), desc->Width, desc->Height);
        return original(device, desc, init, out);
    }
    widened_made(*out, desc->Width, desc->Height, w, h, desc->Format, desc->SampleDesc.Count, desc->BindFlags,
                 static_cast<uint32_t>(desc->Usage), reportAsked);
    return hr;
}

bool widened(void* texture, Widened& out) {
    Record r;
    if (!texture || !record_of(static_cast<ID3D11DeviceChild*>(texture), r))
        return false;
    out = {r.askedWidth, r.askedHeight, r.width, r.height, r.format, r.samples};
    return true;
}

int getdesc_hook_state() { return fnState.load(std::memory_order_acquire); }
uint64_t getdesc_through_vtable() { return callsThroughVtable.load(std::memory_order_relaxed); }
uint64_t getdesc_past_vtable() { return callsPastVtable.load(std::memory_order_relaxed); }
uint64_t getdesc_from_runtime() { return callsFromRuntime.load(std::memory_order_relaxed); }
void* getdesc_function(int which) {
    return which >= 0 && which < 2 * kMaxFunctions && fnState.load(std::memory_order_acquire) == 1 ? fnTargets[which]
                                                                                                    : nullptr;
}
void allow_function_hook(bool on) {
    std::lock_guard guard(fnMutex);
    fnAllowed.store(on, std::memory_order_release);
    if (on && refusedBySwitch && fnState.load(std::memory_order_acquire) == 2)
        fnState.store(0, std::memory_order_release);  // refused for the switch alone: asked again at the next widening
}

uint64_t textures_widened() { return widenedCount.load(std::memory_order_relaxed); }
int64_t first_match_qpc() { return firstMatchQpc.load(std::memory_order_relaxed); }
uint64_t extra_bytes() { return extraByteCount.load(std::memory_order_relaxed); }

uint32_t format_bits(uint32_t f) {
    switch (static_cast<DXGI_FORMAT>(f)) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return 128;
        case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT:
            return 96;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
            return 64;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
            return 32;
        case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM:
            return 16;
        case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_A8_UNORM:
            return 8;
        default:
            return 0;
    }
}

}  // namespace simqvfr::widen
