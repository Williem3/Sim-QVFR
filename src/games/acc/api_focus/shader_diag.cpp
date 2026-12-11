// ACC's API route: shader diagnostics (disassembly) and the early device hook.

#include "games/acc/api_focus/shader_diag.h"

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <utility>
#include <cstdint>

#include "engine/code_patch.h"
#include "engine/object_vtable.h"
#include "log.h"
#include "games/acc/api_focus/eye_params.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

constexpr int kCreateVertexShaderSlot = 12, kCreatePixelShaderSlot = 15, kCreateInputLayoutSlot = 11,
              kCreateComputeShaderSlot = 18;

CreateShaderFn originalCreateVs = nullptr, originalCreatePs = nullptr, originalCreateCs = nullptr;

CreateInputLayoutFn originalCreateLayout = nullptr;

std::unordered_map<void*, KeptLayout> layoutsKept;

std::mutex shaderMutex;

std::unordered_map<void*, std::vector<uint8_t>> shaderCode;

size_t shaderCodeBytes = 0;

simqvfr::ObjectVtable* shaderVtable = nullptr;

ID3D11Device* shaderDevice = nullptr;  // compared only

// [experiment] acc_mvr_late_twins (round 4's test build): D3D11's device creation hooked from xrCreateInstance to the
// game's first frame, so the shaders ACC makes before its session (UE's global shaders: "13 shaders without code",
// accfg10/11) are kept too. Their code is used (twins made) only while round 4 is on (late_twins_gated).
bool lateTwinsOn = false;          // the key, as read at launch

std::atomic<bool> beforeSession{false};  // the device creation hook is on: shaders kept now are "early"

std::unordered_set<void*> earlyShaders;  // (under shaderMutex) kept before the session's own hook

uint64_t earlyKept = 0;                  // how many (the log)

std::atomic<bool> earlyAny{false};       // earlyShaders isn't empty (no lock taken when it is)

// A shader kept before the session whose twins are off now (round 4 off, or acc_mvr_late_twins off): as if no code
bool late_twin_gated(const void* shader) {
    if (!earlyAny.load(std::memory_order_relaxed))
        return false;
    bool early = false;
    {
        std::lock_guard guard(shaderMutex);
        early = earlyShaders.count(const_cast<void*>(shader)) != 0;
    }
    return early && !(lateTwinsOn && rtCutsNow && rt4Now.fixes);
}

bool is_early_shader(const void* shader) {
    if (!earlyAny.load(std::memory_order_relaxed))
        return false;
    std::lock_guard guard(shaderMutex);
    return earlyShaders.count(const_cast<void*>(shader)) != 0;
}

void keep_shader(const void* code, SIZE_T size, void* shader) {
    if (!shader || !code || !size)
        return;
    std::lock_guard guard(shaderMutex);
    if (beforeSession.load(std::memory_order_relaxed)) {
        earlyShaders.insert(shader);
        ++earlyKept;
        earlyAny = true;
    } else if (!earlyShaders.empty()) {
        earlyShaders.erase(shader);  // (an address made again after the session: an ordinary shader now)
    }
    if (shaderCodeBytes + size > (512u << 20))
        return;
    auto& kept = shaderCode[shader];
    shaderCodeBytes += size - kept.size();
    kept.assign(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + size);
}

HRESULT STDMETHODCALLTYPE create_vs(ID3D11Device* dev, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage, void** shader) {
    const HRESULT hr = originalCreateVs(dev, code, size, linkage, shader);
    if (SUCCEEDED(hr) && shader)
        keep_shader(code, size, *shader);
    return hr;
}

HRESULT STDMETHODCALLTYPE create_layout(ID3D11Device* dev, const D3D11_INPUT_ELEMENT_DESC* el, UINT n, const void* sig,
                                        SIZE_T sigSize, ID3D11InputLayout** layout) {
    const HRESULT hr = originalCreateLayout(dev, el, n, sig, sigSize, layout);
    if (SUCCEEDED(hr) && layout && *layout && el && n && sig && sigSize) {
        KeptLayout k;
        k.elements.assign(el, el + n);
        for (UINT i = 0; i < n; ++i) {
            k.names.emplace_back(el[i].SemanticName ? el[i].SemanticName : "");
            k.perInstance = k.perInstance || el[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA;
        }
        k.signature.assign(static_cast<const uint8_t*>(sig), static_cast<const uint8_t*>(sig) + sigSize);
        std::lock_guard guard(shaderMutex);
        if (layoutsKept.size() < 65536)
            layoutsKept[*layout] = std::move(k);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE create_ps(ID3D11Device* dev, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage, void** shader) {
    const HRESULT hr = originalCreatePs(dev, code, size, linkage, shader);
    if (SUCCEEDED(hr) && shader)
        keep_shader(code, size, *shader);
    return hr;
}

// A dump frame's dispatch: logs\acc-dump-<frame>-cs<n>-eye<e>.txt with the compute shader's disassembly, each bound
// parameter buffer's floats as the game wrote them and as the focus view gets them (differences marked), and each
// shader input's size, the game's and the focus view's.
unsigned dumpDispatchN = 0;

uint64_t dumpDispatchFrame = ~0ull;

void dump_dispatch(ID3D11DeviceContext* context, int e, UINT x, UINT y, ID3D11Buffer* const* game, ID3D11Buffer* const* focus,
                   ID3D11ShaderResourceView* const* srvs, ID3D11ShaderResourceView* const* srvTwin, int nSrv, bool pixel) {
    // (pixel: a full-screen draw's pixel shader instead, logs\acc-dump-<frame>-ps<n>-eye<e>.txt, x and y its vertex count
    // and instances; 2026-11-27, the reflection pass's parameters for the focus view and the eye side by side)
    if (dumpDispatchFrame != fs.frame) {
        dumpDispatchFrame = fs.frame;
        dumpDispatchN = 0;
    }
    if (dumpDispatchN >= 120)
        return;
    const unsigned n = dumpDispatchN++;
    const std::wstring path = std::wstring(simqvfr::log_directory()) + L"\\acc-dump-" + std::to_wstring(fs.frame) +
                              (pixel ? L"-ps" : L"-cs") + std::to_wstring(n) + L"-eye" + std::to_wstring(e) + L".txt";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f)
        return;
    std::fprintf(f, pixel ? "draw %u vertices x %u instances, eye %d, frame %llu\n" : "dispatch %u x %u groups, eye %d, frame %llu\n",
                 x, y, e, static_cast<unsigned long long>(fs.frame));
    for (int i = 0; i < nSrv; ++i) {
        if (!srvs[i])
            continue;
        auto size_of = [](ID3D11ShaderResourceView* v, char* out, size_t cap) {
            ComPtr<ID3D11Resource> r;
            v->GetResource(&r);
            D3D11_RESOURCE_DIMENSION dim{};
            r->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                D3D11_TEXTURE2D_DESC d{};
                static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
                std::snprintf(out, cap, "2d %ux%u f%d", d.Width, d.Height, static_cast<int>(d.Format));
            } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
                D3D11_TEXTURE3D_DESC d{};
                static_cast<ID3D11Texture3D*>(r.Get())->GetDesc(&d);
                std::snprintf(out, cap, "3d %ux%ux%u f%d", d.Width, d.Height, d.Depth, static_cast<int>(d.Format));
            } else {
                std::snprintf(out, cap, "dim %d", static_cast<int>(dim));
            }
        };
        char a[64], b[64];
        size_of(srvs[i], a, sizeof(a));
        size_of(srvTwin[i] ? srvTwin[i] : srvs[i], b, sizeof(b));
        std::fprintf(f, "t%d game %s | focus %s%s\n", i, a, b, srvTwin[i] && srvTwin[i] != srvs[i] ? "" : " (the game's)");
    }
    for (int i = 0; i < kSlots; ++i) {
        if (!game[i])
            continue;
        const auto gs = shadows.find(game[i]);
        const std::vector<float>* fv = nullptr;
        for (const auto& [h, pc] : cbPool)
            if (pc.buffer.Get() == focus[i]) {
                fv = &pc.data;
                break;
            }
        for (const auto& m : pairParams)
            for (const auto& [h, pp] : m)
                if (!fv && pp.buffer.Get() == focus[i] && !pp.data.empty())
                    fv = &pp.data;
        for (const auto& [h, tv] : twinViews)  // a View twin: its synthesized floats (2026-11-27, the ambulance)
            if (!fv && tv.buffer.Get() == focus[i] && !tv.data.empty())
                fv = &tv.data;
        std::fprintf(f, "cb%d: game %s, focus %s\n", i, gs != shadows.end() ? "known" : "NOT known",
                     focus[i] == game[i] ? "the game's" : fv ? "rewritten" : "another buffer");
        if (gs == shadows.end())
            continue;
        const std::vector<float>& g = gs->second.floats;
        for (size_t k = 0; k + 4 <= g.size(); k += 4) {
            const bool differs = fv && fv->size() >= k + 4 && std::memcmp(&g[k], &(*fv)[k], 16) != 0;
            std::fprintf(f, "  [%3zu] %14.7g %14.7g %14.7g %14.7g", k / 4, g[k], g[k + 1], g[k + 2], g[k + 3]);
            if (differs)
                std::fprintf(f, "  ->  %14.7g %14.7g %14.7g %14.7g  *", (*fv)[k], (*fv)[k + 1], (*fv)[k + 2], (*fv)[k + 3]);
            std::fprintf(f, "\n");
        }
    }
    ComPtr<ID3D11ComputeShader> shader;
    ComPtr<ID3D11PixelShader> pshader;
    if (pixel)
        context->PSGetShader(&pshader, nullptr, nullptr);
    else
        context->CSGetShader(&shader, nullptr, nullptr);
    std::vector<uint8_t> code;
    {
        std::lock_guard guard(shaderMutex);
        void* key = pixel ? static_cast<void*>(pshader.Get()) : static_cast<void*>(shader.Get());
        if (const auto it = shaderCode.find(key); it != shaderCode.end())
            code = it->second;
    }
    ComPtr<ID3DBlob> text;
    if (!code.empty() && SUCCEEDED(D3DDisassemble(code.data(), code.size(), 0, nullptr, &text)) && text)
        std::fwrite(text->GetBufferPointer(), 1, text->GetBufferSize() ? text->GetBufferSize() - 1 : 0, f);
    else
        std::fprintf(f, "(no disassembly: %s)\n", code.empty() ? "its code not kept" : "D3DDisassemble failed");
    std::fclose(f);
}

HRESULT STDMETHODCALLTYPE create_cs(ID3D11Device* dev, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage, void** shader) {
    const HRESULT hr = originalCreateCs(dev, code, size, linkage, shader);
    if (SUCCEEDED(hr) && shader)
        keep_shader(code, size, *shader);  // (the dump frame's dispatches: dump_dispatch)
    return hr;
}

std::unordered_set<ID3D11Device*> shaderDevices;  // every device given our creation hooks (never twice: one chain each)

void keep_shaders_of(ID3D11Device* dev) {
    if (!dev || shaderDevice == dev || shaderDevices.count(dev))
        return;
    // (one chain of originals for every device: a device whose shader creation is another function, a debug layer's or
    // a wrapper's, isn't given ours)
    void* const slot = (*reinterpret_cast<void***>(dev))[kCreateVertexShaderSlot];
    if (originalCreateVs && slot != reinterpret_cast<void*>(originalCreateVs)) {
        simqvfr::logf("acc api focus: a device whose shader creation is another function (%p, ours chain %p): not kept",
                      slot, reinterpret_cast<void*>(originalCreateVs));
        return;
    }
    shaderDevices.insert(dev);
    auto* vtable = new simqvfr::ObjectVtable;  // never put back: the device may outlive us (object_vtable.h)
    const bool ok = vtable->install(dev, simqvfr::kD3D11DeviceSlots,
                                    {{kCreateVertexShaderSlot, reinterpret_cast<void*>(&create_vs), reinterpret_cast<void**>(&originalCreateVs)},
                                     {kCreatePixelShaderSlot, reinterpret_cast<void*>(&create_ps), reinterpret_cast<void**>(&originalCreatePs)},
                                     {kCreateComputeShaderSlot, reinterpret_cast<void*>(&create_cs), reinterpret_cast<void**>(&originalCreateCs)},
                                     {kCreateInputLayoutSlot, reinterpret_cast<void*>(&create_layout), reinterpret_cast<void**>(&originalCreateLayout)}});
    shaderVtable = vtable;
    shaderDevice = dev;
    simqvfr::logf("acc api focus: shader creation %s on the game's device (a vtable copy), for the pass disassemblies",
                  ok ? "kept" : "NOT kept");
}

// acc_mvr_late_twins: D3D11CreateDevice / D3D11CreateDeviceAndSwapChain hooked (the process's one MinHook) from the
// adapter's configure (xrCreateInstance) to the game's first frame: each device made meanwhile gets our shader creation
// (keep_shaders_of), as LMU's, rF2's and the SCS games' shader probes do (engine/multi_view_shaders.cpp).
using CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                        ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

using CreateDeviceChainFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT,
                                             UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**,
                                             D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

CreateDeviceFn earlyCreateDevice = nullptr;

CreateDeviceChainFn earlyCreateDeviceChain = nullptr;

void* earlyTargets[2] = {};

std::atomic<int> earlyDevices{0};

HRESULT WINAPI early_create_device(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fl,
                                   UINT n, UINT sdk, ID3D11Device** made, D3D_FEATURE_LEVEL* level,
                                   ID3D11DeviceContext** context) {
    const HRESULT hr = earlyCreateDevice(a, t, sw, flags, fl, n, sdk, made, level, context);
    if (SUCCEEDED(hr) && made && *made && beforeSession.load()) {
        keep_shaders_of(*made);
        ++earlyDevices;
    }
    return hr;
}

HRESULT WINAPI early_create_device_chain(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE sw, UINT flags,
                                         const D3D_FEATURE_LEVEL* fl, UINT n, UINT sdk, const DXGI_SWAP_CHAIN_DESC* desc,
                                         IDXGISwapChain** chain, ID3D11Device** made, D3D_FEATURE_LEVEL* level,
                                         ID3D11DeviceContext** context) {
    const HRESULT hr = earlyCreateDeviceChain(a, t, sw, flags, fl, n, sdk, desc, chain, made, level, context);
    if (SUCCEEDED(hr) && made && *made && beforeSession.load()) {
        keep_shaders_of(*made);
        ++earlyDevices;
    }
    return hr;
}

void early_device_hook() {
    static bool tried = false;  // (once a process: xrCreateInstance may come twice)
    if (tried)
        return;
    tried = true;
    HMODULE d3d = LoadLibraryW(L"d3d11.dll");  // (the game loads it in any case: its renderer)
    void* fns[2] = {d3d ? reinterpret_cast<void*>(GetProcAddress(d3d, "D3D11CreateDevice")) : nullptr,
                    d3d ? reinterpret_cast<void*>(GetProcAddress(d3d, "D3D11CreateDeviceAndSwapChain")) : nullptr};
    int status[2] = {-1, -1};
    if (fns[0]) {
        status[0] = simqvfr::hook_create(fns[0], reinterpret_cast<void*>(&early_create_device),
                                         reinterpret_cast<void**>(&earlyCreateDevice));
        if (status[0] == simqvfr::kHookOk)
            status[0] = simqvfr::hook_enable(fns[0]);
        if (status[0] == simqvfr::kHookOk)
            earlyTargets[0] = fns[0];
    }
    if (fns[1]) {
        status[1] = simqvfr::hook_create(fns[1], reinterpret_cast<void*>(&early_create_device_chain),
                                         reinterpret_cast<void**>(&earlyCreateDeviceChain));
        if (status[1] == simqvfr::kHookOk)
            status[1] = simqvfr::hook_enable(fns[1]);
        if (status[1] == simqvfr::kHookOk)
            earlyTargets[1] = fns[1];
    }
    beforeSession = earlyTargets[0] || earlyTargets[1];
    simqvfr::logf("acc mvr late twins: D3D11's device creation %s (D3D11CreateDevice %s, D3D11CreateDeviceAndSwapChain %s): "
                  "shaders made before the session kept, their twins used while round 4 is on",
                  beforeSession ? "hooked until the first frame" : "NOT hooked (the session's device only, as before)",
                  status[0] == simqvfr::kHookOk ? "hooked" : status[0] < 0 ? "not found" : simqvfr::hook_status_name(status[0]),
                  status[1] == simqvfr::kHookOk ? "hooked" : status[1] < 0 ? "not found" : simqvfr::hook_status_name(status[1]));
}

void early_device_unhook() {
    if (!beforeSession.exchange(false))
        return;
    int removed = 0;
    for (void*& t : earlyTargets)
        if (t) {
            removed += simqvfr::hook_disable(t) == simqvfr::kHookOk ? 1 : 0;  // (the detour stays: a thread may be in it)
            t = nullptr;
        }
    size_t kept = 0;
    {
        std::lock_guard guard(shaderMutex);
        kept = earlyShaders.size();
    }
    simqvfr::logf("acc mvr late twins: device creation unhooked at the first frame (%d hooks off); %d devices seen, %zu "
                  "shaders kept before the session's own hook", removed, earlyDevices.load(), kept);
}

}  // namespace api_focus_impl

void api_focus_early_hook() {
    if (lateTwinsOn)
        early_device_hook();
}

}  // namespace acc
