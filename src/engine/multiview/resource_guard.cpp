// GetDesc on a room texture (one layer to the game), safe validation of our own calls, and the video memory guard.
#include "engine/multiview/resource_guard.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"

#include <new>

namespace simqvfr::mv12 {
namespace impl {

// ---- GetDesc on a room texture: one layer to every caller but the runtime ----
SRWLOCK descLock = SRWLOCK_INIT;

const DescClass* class_of(void* self) {
    void* const* vt = *static_cast<void* const* const*>(self);
    for (const DescClass& c : descClasses)
        if (c.vtable.copy() == vt) return &c;
    return nullptr;
}

// The D3D12 runtime reads a resource's desc through its vtable (WARP, 2026-12-15: a one-layer answer to it made our
// slice-1 views invalid and removed the device): its own modules get the real desc, every other caller (the game, NGX)
// one layer. Each other module is logged once.
SRWLOCK callerLock = SRWLOCK_INIT;
bool runtime_module(void* address, bool logIt) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(address), &m))
        return false;
    AcquireSRWLockShared(&callerLock);
    const auto it = callerIsRuntime.find(m);
    const int known = it == callerIsRuntime.end() ? -1 : it->second ? 1 : 0;
    ReleaseSRWLockShared(&callerLock);
    if (known >= 0) return known == 1;
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    const bool runtime = _wcsicmp(name, L"d3d12.dll") == 0 || _wcsicmp(name, L"D3D12Core.dll") == 0 ||
                         _wcsicmp(name, L"d3d12SDKLayers.dll") == 0 || _wcsicmp(name, L"dxgi.dll") == 0;
    AcquireSRWLockExclusive(&callerLock);
    callerIsRuntime[m] = runtime;
    ReleaseSRWLockExclusive(&callerLock);
    if (logIt)
        logf("d3d12 multiview: GetDesc of a room texture asked by %ls: %s", name,
             runtime ? "the runtime's own: its real two layers" : "answered one layer, as the game made it");
    return runtime;
}

D3D12_RESOURCE_DESC* STDMETHODCALLTYPE getDescHook(ID3D12Resource* self, D3D12_RESOURCE_DESC* out) {
    const DescClass* c = class_of(self);
    if (!c || !c->getDesc) {  // (never: the hook is only in the copies it was installed in; not our own entry again)
        std::memset(out, 0, sizeof(*out));
        return out;
    }
    D3D12_RESOURCE_DESC* r = c->getDesc(self, out);
    // (once the module ends: the real desc, our tables and locks untouched: log.h module_ending)
    if (r && !wantRealDesc && !module_ending() && room_of(self) && !runtime_module(_ReturnAddress(), true))
        r->DepthOrArraySize = 1;
    return r;
}
D3D12_RESOURCE_DESC1* STDMETHODCALLTYPE getDesc1Hook(ID3D12Resource2* self, D3D12_RESOURCE_DESC1* out) {
    const DescClass* c = class_of(self);
    if (!c || !c->getDesc1) {  // (never: the hook is only in classes it was installed for)
        std::memset(out, 0, sizeof(*out));
        return out;
    }
    D3D12_RESOURCE_DESC1* r = c->getDesc1(self, out);
    if (r && !wantRealDesc && !module_ending() && room_of(static_cast<ID3D12Resource*>(self)) &&
        !runtime_module(_ReturnAddress(), true))
        r->DepthOrArraySize = 1;
    return r;
}

void report_one_slice(ID3D12Resource* r) {
    AcquireSRWLockExclusive(&descLock);
    bool done = false;
    for (DescClass& c : descClasses)
        if (c.vtable.own() && c.vtable.adopt(r)) {
            done = true;
            break;
        }
    if (!done) {
        for (DescClass& c : descClasses) {
            if (c.vtable.own()) continue;
            ComPtr<ID3D12Resource2> r2;
            const bool two = SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&r2))) && r2.Get() == static_cast<void*>(r);
            void* d0 = nullptr;
            void* d1 = nullptr;
            done =
                two ? c.vtable.install(r, simqvfr_slot_ResourceSlots(),
                                       {{simqvfr_slot_ResourceGetDesc(), reinterpret_cast<void*>(&getDescHook), &d0},
                                        {simqvfr_slot_ResourceGetDesc1(), reinterpret_cast<void*>(&getDesc1Hook), &d1}})
                    : c.vtable.install(r, simqvfr_slot_ResourceGetDesc() + 1,
                                       {{simqvfr_slot_ResourceGetDesc(), reinterpret_cast<void*>(&getDescHook), &d0}});
            if (done) {
                c.getDesc = reinterpret_cast<GetDescFn>(d0);
                c.getDesc1 = reinterpret_cast<GetDesc1Fn>(d1);
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&descLock);
    if (!done && say(kSayGetDesc, 4))
        logf(
            "d3d12 multiview: room texture %p: its GetDesc not narrowed to one layer (a fifth resource class, or its "
            "vtable "
            "unreadable): it answers 2 layers",
            static_cast<void*>(r));
}

// ---- safe validation (Options::validate): each copy, resolve, view and barrier of ours checked against the real desc
// before it is issued; one past the resource is refused and logged once per site (the debug layer isn't there in a
// player's run, and the driver takes such a call as it is). ----
std::atomic<bool> siteSaid[kSites] = {};
std::atomic<uint64_t> validateTicks{0}, validated{0}, validateRefused{0};  // (not mv12::Count: the ABI mirrors it)

struct ValidateClock {  // (its cost, logged each second)
    int64_t t0 = ticks();
    ~ValidateClock() { validateTicks.fetch_add(static_cast<uint64_t>(ticks() - t0), std::memory_order_relaxed); }
};
std::string desc_text(ID3D12Resource* r, const D3D12_RESOURCE_DESC& d, UINT sub) {
    char t[192];
    std::snprintf(t, sizeof(t), "%p %llux%u x%u fmt %d %u mip(s) %u sample(s) flags 0x%x sub %u", static_cast<void*>(r),
                  static_cast<unsigned long long>(d.Width), d.Height, d.DepthOrArraySize, static_cast<int>(d.Format),
                  d.MipLevels, d.SampleDesc.Count, static_cast<unsigned>(d.Flags), sub);
    return t;
}
// True: the copy may be issued (or validation is off).
bool safe_copy(Site site, const D3D12_TEXTURE_COPY_LOCATION& dst, UINT x, UINT y, UINT z,
               const D3D12_TEXTURE_COPY_LOCATION& src, const D3D12_BOX* box) {
    if (ghostProbeOn.load(std::memory_order_relaxed) && dst.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        slice0_audit(site, dst.pResource, dst.SubresourceIndex);
    if (!opts.validate) return true;
    ValidateClock clock;
    if (!dst.pResource || !src.pResource || src.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        return !refused(site, "a copy without both resources, or from a footprint", "-");
    const D3D12_RESOURCE_DESC dd = real_desc(dst.pResource), sd = real_desc(src.pResource);
    const char* why = dst.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
                          ? copy_fault(dd, dst.SubresourceIndex, x, y, z, sd, src.SubresourceIndex, box)
                          : footprint_fault(dd, dst.PlacedFootprint, x, y, sd, src.SubresourceIndex, box);
    if (!why) return !refused(site, nullptr, nullptr);
    char what[640];
    std::snprintf(
        what, sizeof(what), "from %s box %s into %s at %u,%u",
        desc_text(src.pResource, sd, src.SubresourceIndex).c_str(),
        box ? (std::to_string(box->left) + "," + std::to_string(box->top) + "-" + std::to_string(box->right) + "," +
               std::to_string(box->bottom))
                  .c_str()
            : "whole",
        desc_text(dst.pResource, dd, dst.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? dst.SubresourceIndex : 0)
            .c_str(),
        x, y);
    return !refused(site, why, what);
}
bool safe_resolve(Site site, ID3D12Resource* dst, UINT dstSub, ID3D12Resource* src, UINT srcSub, DXGI_FORMAT f) {
    if (ghostProbeOn.load(std::memory_order_relaxed)) slice0_audit(site, dst, dstSub);
    if (!opts.validate) return true;
    ValidateClock clock;
    const D3D12_RESOURCE_DESC dd = real_desc(dst), sd = real_desc(src);
    const char* why = resolve_fault(dd, dstSub, sd, srcSub, f);
    if (!why) return !refused(site, nullptr, nullptr);
    const std::string what = "from " + desc_text(src, sd, srcSub) + " into " + desc_text(dst, dd, dstSub) + " fmt " +
                             std::to_string(static_cast<int>(f));
    return !refused(site, why, what.c_str());
}
bool safe_srv(Site site, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* v) {
    if (!opts.validate || !r) return true;
    ValidateClock clock;
    const D3D12_RESOURCE_DESC d = real_desc(r);
    const char* why = srv_fault(&d, v, is_typeless(d.Format));
    if (!why) return !refused(site, nullptr, nullptr);
    const std::string what = "an SRV (dimension " + std::to_string(v ? static_cast<int>(v->ViewDimension) : -1) +
                             ", fmt " + std::to_string(v ? static_cast<int>(v->Format) : -1) + ") of " +
                             desc_text(r, d, 0);
    return !refused(site, why, what.c_str());
}
bool safe_uav(Site site, ID3D12Resource* r, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v) {
    if (ghostProbeOn.load(std::memory_order_relaxed) && r) {
        const bool array = v && v->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        slice0_audit(site, r, UINT_MAX, v != nullptr, array || (v && v->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D),
                     array ? v->Texture2DArray.FirstArraySlice : 0, array ? v->Texture2DArray.ArraySize : 1);
    }
    if (!opts.validate || !r) return true;
    ValidateClock clock;
    const D3D12_RESOURCE_DESC d = real_desc(r);
    const char* why = uav_fault(&d, v, is_typeless(d.Format));
    if (!why) return !refused(site, nullptr, nullptr);
    const std::string what = "a UAV (dimension " + std::to_string(v ? static_cast<int>(v->ViewDimension) : -1) +
                             ", fmt " + std::to_string(v ? static_cast<int>(v->Format) : -1) + ") of " +
                             desc_text(r, d, 0);
    return !refused(site, why, what.c_str());
}
// Each transition's subresource within its resource (n barriers).
bool safe_barriers(Site site, const D3D12_RESOURCE_BARRIER* b, size_t n) {
    if (!opts.validate) return true;
    ValidateClock clock;
    for (size_t i = 0; i < n; ++i) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !b[i].Transition.pResource) continue;
        const D3D12_RESOURCE_DESC d = real_desc(b[i].Transition.pResource);
        if (const char* why = barrier_fault(d, b[i].Transition.Subresource))
            return !refused(site, why, desc_text(b[i].Transition.pResource, d, b[i].Transition.Subresource).c_str());
    }
    return !refused(site, nullptr, nullptr);
}

// ---- the video memory guard (Options::vramGuardPercent): fail safe before the process's video memory gets tight ----

SRWLOCK memoryLock = SRWLOCK_INIT;
HANDLE budgetEvent = nullptr;         // the OS's budget-change notification on it, when it gives one
std::atomic<uint64_t> vramTestUsage{0}, vramTestBudget{0};  // the tests' figures (budget 0: the adapter's)
std::atomic<uint64_t> vramRefused{0};                       // things of ours the guard left out
std::atomic<uint64_t> vramMade[16] = {};                    // bytes of ours made through the guard, by VramWhat
double vramRestoreMs = 10000;                               // (the tests: a shorter restore)
constexpr const char* kVramThen[] = {"the texture made as the game asked (no room, its passes get no focus views)",
                                     "its pass kept single",
                                     "the focus view not handed back",
                                     "no probe",
                                     "the focus views not copied out (the eyes alone; asked again)",
                                     "no focus image (the eyes alone; asked again)",
                                     "the focus view not copied out",
                                     "the heap made as asked, its passes stay single",
                                     "the final pass kept single",
                                     "stereo ExecuteIndirects left as the game made them (eyes only)",
                                     "that focus view not anti-aliased",
                                     "the mask's focus views read the eye mask",
                                     "the display tail not drawn (the final pass kept single)",
                                     "focus culling not run (the focus views drawn from the eyes' culling)",
                                     "that view's inputs not copied (frame generation repeats the real frame)"};

// The process's local video memory (usage, budget) on `d`'s adapter. False: not known (the guard then allows).
bool memory_info(ID3D12Device* d, DXGI_QUERY_VIDEO_MEMORY_INFO& local) {
    if (const uint64_t b = vramTestBudget.load()) {
        local = {};
        local.Budget = b;
        local.CurrentUsage = vramTestUsage.load();
        return true;
    }
    ComPtr<IDXGIAdapter3> a;
    AcquireSRWLockShared(&memoryLock);
    a = memoryAdapter;
    ReleaseSRWLockShared(&memoryLock);
    if (!a && d) {
        ComPtr<IDXGIFactory4> f;
        ComPtr<IDXGIAdapter3> found;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->EnumAdapterByLuid(d->GetAdapterLuid(), IID_PPV_ARGS(&found)))) {
            AcquireSRWLockExclusive(&memoryLock);
            bool first = false;
            if (!memoryAdapter) {
                memoryAdapter = found;
                first = true;
                DWORD cookie = 0;
                budgetEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (budgetEvent &&
                    FAILED(memoryAdapter->RegisterVideoMemoryBudgetChangeNotificationEvent(budgetEvent, &cookie))) {
                    CloseHandle(budgetEvent);
                    budgetEvent = nullptr;
                }
            }
            a = memoryAdapter;
            const bool notified = budgetEvent != nullptr;
            ReleaseSRWLockExclusive(&memoryLock);
            if (first)
                logf("d3d12 multiview: memory guard: the game's adapter found; the OS's budget-change notification %s",
                     notified ? "registered (checked each frame)" : "not given (usage checked each frame only)");
        }
    }
    return a && SUCCEEDED(a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local));
}

// Something of ours of `extra` bytes: made only while the process's usage plus it stays under the guard (and no frame
// went past it). Refused: logged once for each kind, and the caller goes on as the game asked.
std::atomic<uint64_t> vramPast{0};  // the focus views' own made past the guard (vram_focus_own)
std::atomic<uint32_t> vramPastSaid[16] = {}, vramRefusedSaid[16] = {};  // (lines said, each kind's own caps)
std::atomic<bool> vramShedAsked{false};  // a shed made at once (vram_room_for), for vram_frame's guard to follow
// The focus image the compositor shows (kVramDebugImage: it and its stage) and the copy it is made from
// (kVramDebugRaw), in every mode: refused, the focus area is lost or frozen at its old size, so they are made past the
// guard even with ace_multiview_vram_guard_rooms=1. focusImageOldRule: the tests' control, both optional as before.
std::atomic<bool> focusImageOldRule{false};
bool vram_focus_image(VramWhat what) {
    return (what == kVramDebugRaw || what == kVramDebugImage) && !focusImageOldRule.load(std::memory_order_relaxed);
}
// The focus views' own: a room's second slice, the focus image and every texture of ours without which a focus view, or
// a pass of it, is lost or wrong. Only the slice probe, focus culling's buffers and frame generation's inputs are
// optional: refused, none of them removes or freezes the focus image.
bool vram_focus_own(VramWhat what) {
    if (what == kVramDebugRaw || what == kVramDebugImage) return vram_focus_image(what);
    return what != kVramProbe && what != kVramCull && what != kVramFramegen;
}
bool vram_room_for(ID3D12Device* d, uint64_t extra, VramWhat what, bool* past) {
    if (past) *past = false;
    const uint32_t pct = opts.vramGuardPercent;
    if (!pct) return true;
    DXGI_QUERY_VIDEO_MEMORY_INFO m{};
    const bool known = memory_info(d, m);
    if (!vramOver.load(std::memory_order_relaxed) && (!known || vram_allows(m.CurrentUsage, m.Budget, extra, pct))) {
        vramMade[what].fetch_add(extra, std::memory_order_relaxed);
        return true;
    }
    // Past the guard (or shedding): the focus views' own are made all the same unless ace_multiview_vram_guard_rooms=1
    // (a room left out keeps its passes off the focus views for its whole life: MSAA x4 made at 98% of the budget lost
    // the focus area); what the OS's budget needs back comes from shedding our optional buffers.
    if ((!opts.vramGuardRooms || vram_focus_image(what)) && vram_focus_own(what)) {
        // A room past the OS's budget itself with it: our optional buffers let go first, at once (focus culling's: they
        // free the most), the guard shedding from here until the usage is back under its lower mark. Rooms only: they
        // are made on the game's creation threads, never while a list of ours is recording a culling (the other
        // textures, small, wait for vram_frame's shed).
        if (what == kVramRoom && known && m.Budget && m.CurrentUsage + extra > m.Budget && !vramOver.exchange(true)) {
            const uint64_t culled = cull_shed(true);
            vramShedAsked.store(true, std::memory_order_release);
            logf(
                "d3d12 multiview: memory: %s (%llu MB) would take the process past the OS's budget (%llu + %llu > %llu "
                "MB): SHEDDING now, before it is made: let go focus culling's buffers %llu MB (culling off: the focus "
                "views drawn from the eyes' culling); no new optional buffers of ours until the usage is under the "
                "lower mark",
                kVramNames[what], static_cast<unsigned long long>(extra >> 20),
                static_cast<unsigned long long>(m.CurrentUsage >> 20), static_cast<unsigned long long>(extra >> 20),
                static_cast<unsigned long long>(m.Budget >> 20),
                static_cast<unsigned long long>((culled + (1 << 19)) >> 20));
        }
        vramMade[what].fetch_add(extra, std::memory_order_relaxed);
        vramPast.fetch_add(1);
        if (past) *past = true;
        if (what != kVramRoom && vramPastSaid[what].fetch_add(1) < 4)
            logf(
                "d3d12 multiview: memory: %s (%llu MB) made past the guard: the process uses %llu of %llu MB "
                "(budget), the guard %u%% allows %llu MB%s; the focus views need it %s, our optional buffers are what "
                "the guard sheds",
                kVramNames[what], static_cast<unsigned long long>(extra >> 20),
                static_cast<unsigned long long>(m.CurrentUsage >> 20), static_cast<unsigned long long>(m.Budget >> 20),
                pct, static_cast<unsigned long long>(vram_guard_bytes(m.Budget, pct) >> 20),
                vramOver.load() ? " (shedding: over the OS's budget a while)" : "",
                vram_focus_image(what) ? "(the focus image: always)" : "(ace_multiview_vram_guard_rooms=0)");
        return true;
    }
    vramRefused.fetch_add(1);
    // (each refusal named, 8 a kind: which ones the guard took; a room's is said by make_resource with its texture)
    if (what != kVramRoom && vramRefusedSaid[what].fetch_add(1) < 8)
        logf(
            "d3d12 multiview: memory: %s (%llu MB) not made: the process uses %llu of %llu MB (budget), the guard %u%% "
            "allows %llu MB%s: %s",
            kVramNames[what], static_cast<unsigned long long>(extra >> 20),
            static_cast<unsigned long long>(m.CurrentUsage >> 20), static_cast<unsigned long long>(m.Budget >> 20), pct,
            static_cast<unsigned long long>(vram_guard_bytes(m.Budget, pct) >> 20),
            vramOver.load() ? " (shedding: over the OS's budget a while)" : "", kVramThen[what]);
    return false;
}

namespace {
// {7b0f3c52-6e4a-4d3e-9a71-2f5c8d1e0b94}: the object vram_alive puts in a texture's private data
constexpr GUID kVramAliveGuid = {0x7b0f3c52, 0x6e4a, 0x4d3e, {0x9a, 0x71, 0x2f, 0x5c, 0x8d, 0x1e, 0x0b, 0x94}};
class VramAlive final : public IUnknown {
  public:
    VramAlive(uint32_t what, uint64_t bytes) : what_(what), bytes_(bytes) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (riid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = refs_.fetch_sub(1) - 1;
        if (!n) {
            if (bytes_) vram_unmade(what_, bytes_);  // (the texture is gone: out of the count)
            delete this;
        }
        return n;
    }
    void keep() { bytes_ = 0; }  // (not held by the texture: its bytes stay counted, as before)

  private:
    std::atomic<ULONG> refs_{1};
    uint32_t what_;
    uint64_t bytes_;
};
}  // namespace

void vram_alive(ID3D12Resource* r, VramWhat what, uint64_t bytes) {
    if (!bytes || !opts.vramGuardPercent) return;  // (the guard off: nothing was booked)
    if (!r) return vram_unmade(what, bytes);
    auto* alive = new (std::nothrow) VramAlive(what, bytes);
    if (!alive) return;
    if (FAILED(r->SetPrivateDataInterface(kVramAliveGuid, alive))) alive->keep();
    alive->Release();  // (the texture holds it now)
}
uint64_t vram_counted(VramWhat what) {
    return vramMade[what].load();
}

}  // namespace impl
}  // namespace simqvfr::mv12
